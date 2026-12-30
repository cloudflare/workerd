// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

// Whether EventTarget is the TypeScript implementation (the TS_EVENT_TARGET
// autogate). User code cannot read an autogate, but unlike a JSG class, a
// TypeScript class's source text is not [native code].
const usingTsEventTarget = !Function.prototype.toString
  .call(EventTarget)
  .includes('[native code]');

// Bracket each performance.now() read with Date.now(). In workerd tests, both
// clocks read the live system clock (WorkerTimerChannel::now()), so a thread
// preemption or GC pause between the upstream test's consecutive reads can push
// the deltas apart by more than 30 ms. Bracketing absorbs stalls between the
// reads without widening the +/- 30 ms tolerance on an un-stalled run.
const RELATIVE_MAGNITUDE_ORIGINAL = [
  '  var initial_hrt = self.performance.now();',
  '  var initial_date = Date.now();',
  '  this.step_timeout(function() {',
  '    var final_hrt = self.performance.now();',
  '    var final_date = Date.now();',
  "    assert_approx_equals(final_hrt - initial_hrt, final_date - initial_date, 30, 'High resolution time value increased by approximately the same amount as time from date object');",
].join('\n');

const RELATIVE_MAGNITUDE_BRACKETED = [
  '  var initial_date_before = Date.now();',
  '  var initial_hrt = self.performance.now();',
  '  var initial_date_after = Date.now();',
  '  this.step_timeout(function() {',
  '    var final_date_before = Date.now();',
  '    var final_hrt = self.performance.now();',
  '    var final_date_after = Date.now();',
  '    var min_date_delta = final_date_before - initial_date_after;',
  '    var max_date_delta = final_date_after - initial_date_before;',
  '    assert_approx_equals(',
  '      final_hrt - initial_hrt,',
  '      (min_date_delta + max_date_delta) / 2,',
  '      (max_date_delta - min_date_delta) / 2 + 30,',
  "      'High resolution time value increased by approximately the same amount as time from date object'",
  '    );',
].join('\n');

function bracketRelativeMagnitude(code: string): string {
  const updated = code.replace(
    RELATIVE_MAGNITUDE_ORIGINAL,
    RELATIVE_MAGNITUDE_BRACKETED
  );
  if (updated === code) {
    throw new Error(
      'hr-time/basic.any.js changed upstream; update bracketRelativeMagnitude'
    );
  }
  return updated;
}

export default {
  'basic.any.js': {
    comment:
      'Bracket performance.now() with Date.now() so stalls between consecutive unclamped clock reads do not flake the +/- 30 ms check',
    replace: bracketRelativeMagnitude,
  },
  'idlharness.any.js': {
    comment:
      'The Performance interface object does not have EventTarget as its [[Prototype]], even though performance instances inherit from EventTarget.prototype, except under the TypeScript EventTarget. performance is a lazy instance property of the global scope, so it has no getter. hr-time.idl has a partial AudioWorkletGlobalScope, but the test loads only the html and dom IDL dependencies, so the original interface (from webaudio.idl) is never defined.',
    expectedFailures: [
      'Partial interface AudioWorkletGlobalScope: original interface defined',
      ...(usingTsEventTarget
        ? []
        : [
            'Performance interface: existence and properties of interface object',
          ]),
      'Window interface: attribute performance',
    ],
  },
  'monotonic-clock.any.js': {},
  'window-worker-timeOrigin.window.js': {
    comment:
      'Window-only test that compares timeOrigin with a dedicated Worker created from a blob: URL; workerd has neither Worker nor URL.createObjectURL',
    omittedTests: true,
  },
} satisfies TestRunnerConfig;
