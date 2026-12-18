// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { strictEqual, throws } from 'node:assert';

const boom = new Error('boom');

// ErrorEvent.filename reflects the script origin, which the two module
// registries name differently: the bare module name under the original
// registry, the module's canonical URL under the new one.
const expectedFilename = Cloudflare.compatibilityFlags.new_module_registry
  ? 'file:///bundle/worker'
  : 'worker';

// The events for `boom` and 'boom', which checkOneEvent() checks after
// reportError() returns. The listener must not check them itself: under
// spec_compliant_dispatch_exceptions an exception that a listener throws is
// reported rather than thrown, and reportError() only logs an exception
// reported while its event is being dispatched, so a failed check would not
// fail the test. The tests below that report other values check their own
// events.
const events = [];
addEventListener('error', (event) => {
  if (event.error === boom || event.error === 'boom') {
    events.push(event);
  }
});

// Checks that exactly one event was recorded, for `error`, with the given
// message and location, and clears the record.
function checkOneEvent(error, message, lineno, colno) {
  strictEqual(events.length, 1);
  const [event] = events.splice(0);
  strictEqual(event.isTrusted, true);
  strictEqual(event.error, error);
  strictEqual(event.message, message);
  strictEqual(event.filename, expectedFilename);
  strictEqual(event.lineno, lineno);
  strictEqual(event.colno, colno);
}

reportError('boom');
checkOneEvent('boom', 'Uncaught boom', 42, 0);

throws(() => reportError(), {
  message:
    "Failed to execute 'reportError' on 'ServiceWorkerGlobalScope': " +
    "parameter 1 is not of type 'Value'.",
});

export const reportErrorTest = {
  test() {
    // TODO(soon): We are limited in what we can test here because we cannot
    // inspect the log output and workerd does not implement that WorkerTracer
    // used for collecting data for tail workers. The best we can currently do
    // is make sure the basic API is working and that the event is dispatched.

    // An Error is located where it was made.
    reportError(boom);
    checkOneEvent(boom, 'Uncaught Error: boom', 6, 13);

    // A value without a stack of its own is located where reportError() was
    // called, here at a column other than 0.
    reportError('boom');
    checkOneEvent('boom', 'Uncaught boom', 64, 4);
  },
};

// A value without a stack of its own takes its location from the frame that
// called reportError(), never from the bootstrap function that implements it.
// With no such frame on the stack, as when a promise reaction calls
// reportError() itself, the event has no location.
export const noCallerFrame = {
  async test() {
    const value = 'no caller frame';
    const events = [];
    const listener = (event) => {
      if (event.error === value) {
        events.push(event);
      }
    };
    addEventListener('error', listener);
    try {
      await Promise.resolve(value).then(reportError);
    } finally {
      removeEventListener('error', listener);
    }
    strictEqual(events.length, 1);
    strictEqual(events[0].message, 'Uncaught no caller frame');
    strictEqual(events[0].filename, 'undefined');
    strictEqual(events[0].lineno, 0);
    strictEqual(events[0].colno, -1);
  },
};

// Not a constructor, like the JSG method it replaced: every way of
// constructing it throws before anything is reported.
export const notAConstructor = {
  test() {
    const before = events.length;
    throws(() => new reportError(boom), {
      name: 'TypeError',
      message: 'reportError is not a constructor',
    });
    throws(() => Reflect.construct(reportError, [boom]), TypeError);
    throws(() => Reflect.construct(Object, [], reportError), TypeError);
    throws(() => class extends reportError {}, TypeError);
    strictEqual('prototype' in reportError, false);
    strictEqual(events.length, before);
  },
};

// WebIDL: an operation's length is its number of required arguments.
export const length = {
  test() {
    const descriptor = Object.getOwnPropertyDescriptor(reportError, 'length');
    strictEqual(descriptor.value, 1);
    strictEqual(descriptor.writable, false);
    strictEqual(descriptor.enumerable, false);
    strictEqual(descriptor.configurable, true);
  },
};

// A value with a stack of its own, such as an Error, keeps the location V8
// gives it, the innermost frame of that stack, even when that frame is the
// bootstrap's. Only a location V8 took from the current stack is moved out of
// the bootstrap. structuredClone() makes its TypeError in the bootstrap.
function bootstrapError() {
  try {
    structuredClone();
  } catch (error) {
    return error;
  }
  throw new Error('structuredClone() did not throw');
}

// Reports `error` with `report`, and returns the 'error' event it fires.
async function errorEventFor(error, report) {
  const { promise, resolve } = Promise.withResolvers();
  const listener = (event) => {
    if (event.error === error) {
      resolve(event);
    }
  };
  addEventListener('error', listener);
  try {
    report();
    return await promise;
  } finally {
    removeEventListener('error', listener);
  }
}

// Checks that `event` gives the location of the innermost frame of `error`'s
// own stack, in the bootstrap's structured-clone script.
function checkOwnLocation(event, error) {
  const frame = error.stack.split('\n')[1];
  const [, filename, line, column] = /\(?([^\s()]+):(\d+):(\d+)\)?$/.exec(
    frame
  );
  strictEqual(filename, 'workerd:per-isolate/structured-clone');
  strictEqual(event.filename, filename);
  strictEqual(event.lineno, Number(line));
  // The stack counts columns from 1, the event from 0.
  strictEqual(event.colno, Number(column) - 1);
}

export const ownLocationFromReportError = {
  async test() {
    const error = bootstrapError();
    checkOwnLocation(
      await errorEventFor(error, () => reportError(error)),
      error
    );
  },
};

export const ownLocationFromMicrotask = {
  async test() {
    const error = bootstrapError();
    const event = await errorEventFor(error, () =>
      queueMicrotask(() => {
        throw error;
      })
    );
    checkOwnLocation(event, error);
  },
};

// Listener exceptions are reported only under this flag; without it they
// propagate to the dispatchEvent() caller.
export const ownLocationFromListener = {
  async test() {
    if (!Cloudflare.compatibilityFlags.spec_compliant_dispatch_exceptions) {
      return;
    }
    const error = bootstrapError();
    const target = new EventTarget();
    target.addEventListener('foo', () => {
      throw error;
    });
    const event = await errorEventFor(error, () =>
      target.dispatchEvent(new Event('foo'))
    );
    checkOwnLocation(event, error);
  },
};
