// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright © web-platform-tests contributors. BSD license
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

import { default as path } from 'node:path';
import {
  FilterList,
  type UnknownFunc,
  type WptFiles,
  getWptText,
  sanitize_unpaired_surrogates,
  getHostInfo,
  getBindingPath,
} from './common';

import { Test } from './test';

// These imports introduce functions into the global scope, so that WPT tests can call them

// Test, promise_test, async_test, test
import './test';

// WPT assert_ functions
import './assertions';

// Other functions from the WPT harness that need to be exposed to tests
import './utils';

// Modifications we need to make to global types for testing
import './globals';

type CommonOptions = {
  // Brief explanation of why these options were set for a test
  comment?: string;
  // Print information about each subtest within this test as it runs
  verbose?: boolean;
  // Function executed before running the test
  before?: () => void;
  // Function executed after running the test
  after?: () => void;
  // Function that modifies the test code before it's run
  replace?: (code: string) => string;
  // Execute only this test
  only?: boolean;
  // If true, evaluate the test code within a top-level block. Otherwise, the test runs within the
  // scope of an anonymous function.
  runInGlobalScope?: boolean;
};

type SuccessOptions = {
  expectedFailures?: undefined;
  disabledTests?: undefined;
  omittedTests?: undefined;
};

type ErrorOptions = {
  // A comment is mandatory when there are expected failure, skipped tests or excluded tests
  comment: string;

  // Known errors when running the tests
  expectedFailures?: (string | RegExp)[] | true;

  // Tests that cannot be run for now, either due to harness limitations, workerd bugs or
  // features not yet implemented.
  disabledTests?: (string | RegExp)[] | true;

  // Tests that we have decided not to use. These are omitted from results and coverage
  // calculations.
  omittedTests?: (string | RegExp)[] | true;
};

type TestRunnerOptions = CommonOptions & (SuccessOptions | ErrorOptions);

export type TestRunnerConfig = {
  [key: string]: TestRunnerOptions;
};

type Env = {
  unsafe: { eval: (code: string, name?: string) => unknown };
  WPT_FILES: WptFiles;
  SIDECAR_HOSTNAME: string | null;
  HTTP_PORT: string | null;
  HTTPS_PORT: string | null;
  [key: string]: unknown;
};

type TestCase = {
  test(_: unknown, env: Env): Promise<void> | void;
};

// Singleton object used to pass test state between the runner and the harness functions available
// to the evaled  WPT test code.
class RunnerState {
  // URL corresponding to the current test file, based on the WPT directory structure.
  testUrl: URL;

  // Filename of the current test. Used in error messages.
  testFileName: string;

  // Path of the tested directory within the WPT tree (e.g. fetch/api).
  wptPath: string;

  // The worker environment. Used to allow fetching resources in the test.
  env: Env;

  // Makes test options available from assertion functions
  options: TestRunnerOptions;

  // A test is pushed to this list as soon as it is discovered
  subtests: Test[] = [];

  // Callbacks to be run once the entire test is done.
  completionCallbacks: UnknownFunc[] = [];

  // The test covering the whole file, if it called setup({single_test: true})
  singleTest?: Test;

  // The range of subsetTest() calls that run, numbered from 1, as selected by a variant
  subsetRange: SubsetRange;

  // The number of subsetTest() calls so far
  subsetTestCount = 0;

  constructor(
    testUrl: URL,
    testFileName: string,
    wptPath: string,
    env: Env,
    options: TestRunnerOptions
  ) {
    this.testUrl = testUrl;
    this.testFileName = testFileName;
    this.wptPath = wptPath;
    this.env = env;
    this.options = options;
    this.subsetRange = parseSubsetRange(testUrl.search) ?? {
      start: 1,
      end: Infinity,
    };
  }

  async validate(): Promise<void> {
    // Exception handling is set up on every promise in the test function that created it.
    await Promise.all(this.subtests.map((t) => t.promise ?? Promise.resolve()));

    for (const cleanFn of this.completionCallbacks) {
      cleanFn();
    }

    const expectedFailures = new FilterList(this.options.expectedFailures);
    const unexpectedFailures = [];

    for (const subtest of this.subtests) {
      const err = subtest.error;

      if (err instanceof Error) {
        if (!expectedFailures.delete(err.message)) {
          err.message = sanitize_unpaired_surrogates(err.message);
          console.warn(err);
          unexpectedFailures.push(err.message);
        } else if (this.options.verbose) {
          err.message = sanitize_unpaired_surrogates(err.message);
          console.warn('Expected failure: ', err);
        }
      }
    }

    if (unexpectedFailures.length > 0) {
      console.error(
        'The following tests unexpectedly failed:',
        JSON.stringify(unexpectedFailures, null, 2)
      );
    }

    const unexpectedSuccess = expectedFailures.getUnmatched();
    // TODO(soon): Once we have a list of successful assertions, we should throw an error if a
    // regex also matches successful tests. This can be done once we implement wpt.fyi report
    // generation.

    if (unexpectedSuccess.size > 0) {
      console.error(
        'The following tests were expected to fail but instead succeeded:',
        JSON.stringify(
          [...unexpectedSuccess].map((v) => v.toString()),
          null,
          2
        )
      );
    }

    if (unexpectedFailures.length > 0 || unexpectedSuccess.size > 0) {
      throw new Error(
        `${this.testFileName} failed. Please update the test config.`
      );
    }
  }
}

declare global {
  // Current RunnerState
  var state: RunnerState;
  // All RunnerStates (to get results later), by unitKey()
  var results: { [unit: string]: RunnerState };
}

type SubsetRange = {
  start: number;
  end: number;
};

// Parses a variant query that selects a range of subsetTest() calls, as /common/subset-tests.js
// does: `?1-10` runs the first ten, and `?151-last` all from the 151st on.
function parseSubsetRange(variant: string): SubsetRange | undefined {
  const match = /^\?(\d+)-(\d+|last)$/.exec(variant);
  if (!match) {
    return undefined;
  }

  return {
    start: Number(match[1]),
    end: match[2] === 'last' ? Infinity : Number(match[2]),
  };
}

// A test file, or one of its variants, which runs as a separate unit with its own results.
type TestUnit = {
  file: string;
  // The variant's query string, or '' for the whole file
  variant: string;
};

function unitKey(unit: TestUnit): string {
  return unit.file + unit.variant;
}

// A file whose variants all select ranges of subsetTest() calls runs each variant as a separate
// unit, as WPT does, so that a sharded target can divide a file's subtests among its shards.
// Files with expected failures run whole, so that each expected failure is checked against all of
// their subtests.
function testUnits(
  file: string,
  options: TestRunnerOptions | undefined,
  env: Env
): TestUnit[] {
  const whole = [{ file, variant: '' }];
  if (
    options === undefined ||
    options.expectedFailures !== undefined ||
    options.disabledTests === true ||
    options.omittedTests === true
  ) {
    return whole;
  }

  const { variants } = parseWptMetadata(String(getWptText(env, file)));
  if (
    variants.length === 0 ||
    !variants.every((v) => parseSubsetRange(v) !== undefined)
  ) {
    return whole;
  }

  return variants.map((variant) => ({ file, variant }));
}

const COLORS = {
  FOREGROUND: 30,
  BACKGROUND: 40,
  BLACK: 0,
  RED: 1,
  GREEN: 2,
  YELLOW: 3,
  BLUE: 4,
  MAGENTA: 5,
  CYAN: 6,
  WHITE: 7,
};

function colorPrint(
  fn: (...args: unknown[]) => void,
  color: number
): (...args: unknown[]) => void {
  return (...args: unknown[]): void => {
    fn(`\x1b[${color}m`, ...args, '\x1b[0m');
  };
}

globalThis.console.info = colorPrint(
  console.info,
  COLORS.FOREGROUND + COLORS.BLUE
);
globalThis.console.warn = colorPrint(
  console.warn,
  COLORS.FOREGROUND + COLORS.YELLOW
);
globalThis.console.error = colorPrint(
  console.error,
  COLORS.FOREGROUND + COLORS.RED
);

class WPTMetadata {
  // Specifies the Javascript global scopes for the test. (Not currently supported)
  global: string[] = [];
  // Specifies additional JS scripts to execute.
  scripts: string[] = [];
  // Adjusts the timeout for the tests in this file. (Not currently supported)
  timeout?: string;
  // Sets a human-readable title for the entire test file. (Not currently supported.)
  title?: string;
  // Query strings (e.g. `?1-10`) for variants of this test. Variants that select a range of
  // subsetTest() calls run as separate units (see testUnits()); others are not supported.
  variants: string[] = [];
}

function parseWptMetadata(code: string): WPTMetadata {
  const meta = new WPTMetadata();

  for (const { groups } of code.matchAll(
    /\/\/ META: (?<key>\w+)=(?<value>.+)/g
  )) {
    if (!groups || !groups.key || !groups.value) {
      continue;
    }

    switch (groups.key) {
      case 'global':
        meta.global = groups.value.split(',');
        break;

      case 'script': {
        meta.scripts.push(groups.value);
        break;
      }

      case 'timeout':
        meta.timeout = groups.value;
        break;

      case 'title':
        meta.title = groups.value;
        break;

      case 'variant':
        meta.variants.push(groups.value);
        break;
    }
  }

  return meta;
}

const EXCLUDED_PATHS = new Set([
  // Implemented in harness.ts
  '/common/subset-tests-by-key.js',
  '/common/subset-tests.js',
  '/resources/utils.js',
  '/common/utils.js',
  '/common/get-host-info.sub.js',
  '/common/sab.js',
]);

function replaceInterpolation(code: string): string {
  const hostInfo = getHostInfo();

  return code
    .replace(/\{\{host\}\}/g, hostInfo.REMOTE_HOST)
    .replace(/\{\{hosts\[alt\]\[www\]\}\}/g, hostInfo.REMOTE_HOST)
    .replace(/\{\{ports\[http\]\[0\]\}\}/g, hostInfo.HTTP_PORT)
    .replace(/\{\{ports\[http\]\[1\]\}\}/g, hostInfo.HTTP_PORT)
    .replace(/\{\{ports\[https\]\[0\]\}\}/g, hostInfo.HTTPS_PORT)
    .replace(/\{\{ports\[ws\]\[0\]\}\}/g, hostInfo.WS_PORT)
    .replace(/\{\{ports\[wss\]\[0\]\}\}/g, hostInfo.WSS_PORT)
    .replace(/\{\{ports\[h2\]\[0\]\}\}/g, hostInfo.HTTPS_PORT);
}

function getCodeAtPath(
  env: Env,
  wptPath: string,
  base: string,
  rawPath: string,
  replace?: (code: string) => string
): string {
  const bindingPath = getBindingPath(base, rawPath, wptPath);

  if (EXCLUDED_PATHS.has(bindingPath)) {
    return '';
  }

  const rawCode = getWptText(env, bindingPath);
  if (rawCode === undefined) {
    // We only have access to the files explicitly declared in the .wd-test, not the full WPT
    // checkout, so it's possible for tests to include things we can't load.
    throw new Error(
      `Test file ${bindingPath} not found. Update build/wpt_tool.py to handle this case.`
    );
  }

  let code = rawCode;
  if (replace) {
    code = replace(code);
  }

  return replaceInterpolation(code);
}

function evalAsBlock(
  env: Env,
  runInGlobalScope: boolean,
  files: string[]
): void {
  const code = files.join('\n');
  // Name the script after the test file, so error locations (e.g. ErrorEvent.filename) point at it
  const name = globalThis.state.testUrl.href;

  if (runInGlobalScope) {
    // In this mode, the scope of const, let and function declarations is limited to stop tests
    // from interfering with each other.
    env.unsafe.eval(`{ ${code} }`, name);
  } else {
    // Additionally, use an IIFE to limit the scope of var and manipulation of the global scope
    env.unsafe.eval(`(function () { ${code} })();`, name);
  }
}

type Runner = {
  run: (file: string) => TestCase | Record<string, never>;
  printResults: () => TestCase;
};

// `moduleBase` is the test target's name (e.g. `fetch/api-ts`), used to name
// generated output. `wptPath` is the tested directory's path within the WPT
// tree (e.g. `fetch/api`); test URLs are rooted there so relative resource
// URLs resolve against the WPT server's layout regardless of the target name.
// `env` is the worker's environment, as imported from `cloudflare:workers`. A
// target with Bazel's `shard_count` runs as TEST_TOTAL_SHARDS shards, and the
// shard numbered TEST_SHARD_INDEX runs every TEST_TOTAL_SHARDS-th test unit
// (see testUnits()), starting at TEST_SHARD_INDEX.
export function createRunner(
  config: TestRunnerConfig,
  moduleBase: string,
  wptPath: string,
  allTestFiles: string[],
  env: Env
): Runner {
  const testsNotFound = new Set(Object.keys(config)).difference(
    new Set(allTestFiles)
  );

  if (testsNotFound.size > 0) {
    throw new Error(
      `Configuration was provided for the following tests that have not been found in the WPT repo: ${[...testsNotFound].join(', ')}`
    );
  }

  const shardCount = Number(env.TEST_TOTAL_SHARDS ?? 1);
  const shardIndex = Number(env.TEST_SHARD_INDEX ?? 0);
  const shardUnits = allTestFiles
    .flatMap((file) => testUnits(file, config[file], env))
    .filter((_, i) => i % shardCount === shardIndex);

  const onlyFlagUsed = Object.values(config).some((options) => options.only);
  globalThis.results = {};

  return {
    run(file: string): TestCase | Record<string, never> {
      const units = shardUnits.filter((unit) => unit.file === file);
      if (units.length === 0) {
        // The file runs in another shard.
        return {};
      }

      if (onlyFlagUsed && !config[file]?.only) {
        // Return an empty object to avoid printing extra output from all the other disabled test cases.
        return {};
      }

      return {
        async test(_: unknown, env: Env): Promise<void> {
          // Run every unit even if one fails, so that each has results to report.
          const failures = [];
          for (const unit of units) {
            try {
              await runTest(config[file], env, wptPath, unit);
            } catch (err) {
              failures.push(err);
            }
          }

          if (failures.length > 0) {
            throw failures.length === 1
              ? failures[0]
              : new AggregateError(failures, `${file} failed`);
          }
        },
      };
    },
    printResults(): TestCase {
      return {
        test(_: unknown, env: Env): void {
          printResults(config, allTestFiles, shardUnits, moduleBase, env);
        },
      };
    },
  };
}

async function runTest(
  options: TestRunnerOptions | undefined,
  env: Env,
  wptPath: string,
  unit: TestUnit
): Promise<void> {
  const { file } = unit;
  if (!options) {
    throw new Error(
      `Missing test configuration for ${file}. Specify '${file}': {} for default options.`
    );
  }

  const testUrl = new URL(
    path.join(wptPath, file),
    `http://${env.SIDECAR_HOSTNAME ?? 'localhost'}`
  );

  // If the environment variable HTTP_PORT is set, the wpt server is running as a sidecar.
  // Update the URL's port so we can connect to it
  testUrl.port = env.HTTP_PORT ?? '';
  testUrl.search = unit.variant;

  globalThis.state = new RunnerState(
    testUrl,
    unitKey(unit),
    wptPath,
    env,
    options
  );
  globalThis.results[unitKey(unit)] = globalThis.state;

  if (options.disabledTests === true) {
    console.warn(
      `All tests in ${file} have been disabled because "${options.comment}".`
    );
    return;
  }

  if (options.omittedTests === true) {
    console.warn(
      `All tests in ${file} have been omitted because "${options.comment}".`
    );
    return;
  }

  const meta = parseWptMetadata(String(getWptText(env, file)));

  if (options.before) {
    options.before();
  }

  const files = [];

  for (const script of meta.scripts) {
    files.push(getCodeAtPath(env, wptPath, path.dirname(file), script));
  }

  files.push(getCodeAtPath(env, wptPath, './', file, options.replace));

  try {
    evalAsBlock(env, options.runInGlobalScope ?? false, files);
  } catch (err) {
    // In single test mode, a top-level exception fails the single test rather than the file.
    const singleTest = globalThis.state.singleTest;
    if (!singleTest) {
      throw err;
    }

    singleTest.step(() => {
      throw err;
    });
  }

  if (options.after) {
    options.after();
  }

  // The WPT IDL harness (idlharness.js) uses eval() inside async promise callbacks
  // (e.g., to create test objects via `eval('new URL("http://foo")')`).  The workerd
  // runtime only allows eval() while env.unsafe.eval() is on the call stack (the
  // evalAllowed flag is reset once env.unsafe.eval returns).  Async test callbacks
  // run when state.validate() awaits their promises, so native eval() would fail.
  // Install the shim here — after evalAsBlock and options.after have finished — so
  // it covers exactly the async-callback phase.
  const originalEval = globalThis.eval;
  globalThis.eval = ((code: string): unknown =>
    env.unsafe.eval(code)) as typeof globalThis.eval;

  try {
    await globalThis.state.validate();
  } finally {
    globalThis.eval = originalEval;
  }
}

function printResults(
  config: TestRunnerConfig,
  allTestFiles: string[],
  shardUnits: TestUnit[],
  moduleBase: string,
  env: Env
): void {
  const results: string[] = [];

  if (env.GEN_TEST_CONFIG) {
    results.push(generateConfig(config, allTestFiles, moduleBase));
  }

  // The report and stats cover the units this shard ran.
  const units = shardUnits.flatMap((unit): [TestUnit, TestRunnerOptions][] => {
    const options = config[unit.file];
    return options ? [[unit, options]] : [];
  });

  if (env.GEN_TEST_REPORT) {
    results.push(generateReport(units));
  }

  if (env.GEN_TEST_STATS) {
    results.push(generateStats(moduleBase, units));
  }

  console.log(results.join('\n\n***\n\n'));
}

function generateConfig(
  config: TestRunnerConfig,
  allTestFiles: string[],
  moduleBase: string
): string {
  const generatedConfig: TestRunnerConfig = {};
  for (const file of allTestFiles) {
    // Copy config if the user has created any so far, else initialize to blank
    generatedConfig[file] = config[file] ?? {};
  }

  return `\x1b[1;7;35m*** Copy this config to src/wpt/${moduleBase}-test.ts ***\x1b[0m

// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

export default ${JSON.stringify(generatedConfig, null, 2)} satisfies TestRunnerConfig;`;
}

class WPTTestResult {
  test: string;
  status: 'OK' | 'ERROR';
  subtests: WPTSubtestResult[] = [];
  // TODO(soon): Track elapsed time
  duration: number = 0;

  constructor(result: RunnerState, options: TestRunnerOptions) {
    this.test = WPTTestResult.#getTestNameFromUrl(result.testUrl);
    this.status = options.disabledTests === true ? 'ERROR' : 'OK';
    this.subtests = result.subtests.map((r) => new WPTSubtestResult(r));
  }

  static #getTestNameFromUrl(testUrl: URL): string {
    const testNameUrl = new URL(testUrl);
    testNameUrl.pathname = testNameUrl.pathname.replace('.js', '.html');
    return testNameUrl.href.slice(testNameUrl.origin.length);
  }
}

class WPTSubtestResult {
  name: string;
  status: 'PASS' | 'FAIL';
  message?: string;
  isExpectedFailure?: true;

  constructor(result: Test) {
    this.name = sanitize_unpaired_surrogates(result.name);
    if (result.error instanceof Error) {
      this.message = result.error.message;
      // TODO(soon): This is true in main, but not necessarily if you run a report in local dev
      this.isExpectedFailure = true;
      this.status = 'FAIL';
    } else if (result.error === 'DISABLED') {
      this.isExpectedFailure = true;
      this.status = 'FAIL';
    } else {
      this.status = 'PASS';
    }
  }
}

function generateReport(units: [TestUnit, TestRunnerOptions][]): string {
  const results: WPTTestResult[] = [];
  for (const [unit, options] of units) {
    const testResult = globalThis.results[unitKey(unit)];
    if (!testResult) {
      throw new Error(
        `Unable to find test results for ${unitKey(unit)}. This is probably a harness bug`
      );
    }

    results.push(new WPTTestResult(testResult, options));
  }

  return JSON.stringify({ results }, null, 2);
}

class Stats {
  moduleBase: string;
  coverage = new CoverageStats();
  pass = new PassStats();

  constructor(moduleBase: string) {
    this.moduleBase = moduleBase;
  }

  toList(): unknown[] {
    return [this.moduleBase, ...this.coverage.toList(), ...this.pass.toList()];
  }
}

// Counts test units (see testUnits()), as WPT counts tests: a file that splits into range variants
// counts once per variant. (Counted by file, it would count once in each shard that runs some of its
// variants, since wpt_logs.py adds up the stats of a target's shards.)
class CoverageStats {
  ok: number = 0;
  disabled: number = 0;

  get total(): number {
    return this.ok + this.disabled;
  }

  get ok_percent(): number {
    return (this.ok / this.total) * 100;
  }

  toList(): unknown[] {
    return [this.ok, this.disabled, this.total, this.ok_percent.toFixed(0)];
  }
}

class PassStats {
  pass: number = 0;
  fail: number = 0;
  disabled: number = 0;

  get total(): number {
    return this.pass + this.fail + this.disabled;
  }

  get pass_percent(): number {
    return (this.pass / this.total) * 100;
  }

  toList(): unknown[] {
    return [
      this.pass,
      this.fail,
      this.disabled,
      this.total,
      this.pass_percent.toFixed(0),
    ];
  }
}

function generateStats(
  moduleBase: string,
  units: [TestUnit, TestRunnerOptions][]
): string {
  const stats = new Stats(moduleBase);

  for (const [unit, options] of units) {
    if (options.disabledTests === true) {
      stats.coverage.disabled++;
    } else if (options.omittedTests !== true) {
      stats.coverage.ok++;
    }

    const testResult = globalThis.results[unitKey(unit)];

    if (!testResult) {
      throw new Error(
        `Unable to find test results for ${unitKey(unit)}. This is probably a harness bug`
      );
    }

    for (const subtestResult of testResult.subtests) {
      if (subtestResult.error === 'DISABLED') {
        stats.pass.disabled++;
      } else if (subtestResult.error instanceof Error) {
        stats.pass.fail++;
      } else if (subtestResult.error === undefined) {
        stats.pass.pass++;
      }
    }
  }

  return JSON.stringify(stats.toList());
}
