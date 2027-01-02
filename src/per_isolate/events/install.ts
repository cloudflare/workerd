'use strict';

// Installs EventTarget, Event and CustomEvent, and the classes of the events
// the runtime fires that are implemented here (open-event.ts, ...), under
// the TS_EVENT_TARGET autogate, in place of the C++ classes: main-post.ts
// calls installEvents(), then applyCompatFlags(), once it has installed the
// C++ classes from GlobalNestedTypes (api/global-scope.h). Under
// TS_ABORT_SIGNAL as well, it installs AbortSignal and AbortController
// (abort/abort-signal.ts).
//
// The TypeScript classes take the C++ ones' places on the global scope's
// prototype chain, where main-post.ts put them, as TS_TEXT_DECODER's
// TextDecoder does. The C++ classes stay registered, but register no
// members: the runtime's own targets (the global scope, AbortSignal,
// WebSocket, ...) and the events whose classes extend ExtendableEvent
// (FetchEvent, ...) are still C++ objects, and inherit from the TypeScript
// classes instead, which adopt them.

import type { EventExports } from './event';
import type { EventTargetExports } from './event-target';
import type { OpenEventExports } from './open-event';
import type { CloseEventExports } from './close-event';
import type { ErrorEventExports } from './error-event';
import type { PromiseRejectionEventExports } from './promise-rejection-event';
import type { MessageEventExports } from './message-event';
import type { AbortInternalsExports } from '../abort/abort-internals';
import type { AbortSignalExports } from '../abort/abort-signal';

const {
  ObjectDefineProperty,
  ObjectGetOwnPropertyDescriptor,
  ObjectGetPrototypeOf,
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
} = primordials;

const { getNativeConstructors } = nativeOps('events');

const { kUsesTypeScript: kTypeScriptAbortSignal } =
  require('abort/abort-internals') as AbortInternalsExports;

interface Constructor {
  readonly name: string;
  readonly prototype: object;
}

// The exposed WorkerGlobalScope class, which main-post.ts installs from
// GlobalNestedTypes.
function getWorkerGlobalScopeClass(): Constructor {
  return nativeOps('globals').getGlobalNestedTypes()
    .WorkerGlobalScope as unknown as Constructor;
}

// ServiceWorkerGlobalScope.prototype, where main-post.ts puts Event and
// CustomEvent, and WorkerGlobalScope.prototype, where it puts EventTarget:
// both the global's, and that of the exposed WorkerGlobalScope class, which
// JSG builds from a different template.
function getGlobalScopePrototypes(): {
  globalPrototype: object;
  workerGlobalScopePrototype: object;
  workerGlobalScopeClassPrototype: object;
} {
  const globalPrototype = ObjectGetPrototypeOf(globalThis) as object;
  const workerGlobalScopePrototype = ObjectGetPrototypeOf(
    globalPrototype
  ) as object;
  const workerGlobalScopeClassPrototype = getWorkerGlobalScopeClass().prototype;
  return {
    globalPrototype,
    workerGlobalScopePrototype,
    workerGlobalScopeClassPrototype,
  };
}

// Replaces the C++ class that main-post.ts defined on `holder` as `name` with
// `value`, keeping the property's place and attributes. Throws if there is
// none there, so that a change to the global scope's shape fails the
// bootstrap rather than leaving the C++ class in place.
function replaceClass(
  holder: object,
  name: string,
  value: unknown,
  enumerable: boolean
): void {
  if (ObjectGetOwnPropertyDescriptor(holder, name) === undefined) {
    throw new TypeErrorCtor(`The global scope has no ${name} to replace.`);
  }
  ObjectDefineProperty(holder, name, {
    __proto__: null,
    value,
    writable: true,
    enumerable,
    configurable: true,
  } as PropertyDescriptor);
}

function replaceClasses(
  holder: object,
  pairs: (readonly [string, unknown])[],
  enumerable: boolean
): void {
  for (let i = 0; i < pairs.length; i++) {
    const pair = pairs[i];
    if (pair === undefined) continue;
    replaceClass(holder, pair[0], pair[1], enumerable);
  }
}

// Makes `child`, a C++ class that extends `nativeParent` directly, extend
// `parent` instead: its prototype inherits from parent.prototype, and the
// class itself from `parent`, for the static members. Throws if `child` does
// not extend `nativeParent`, so that a change to the C++ classes fails the
// bootstrap rather than leaving a class on the C++ chain.
function reparent(
  child: Constructor,
  nativeParent: Constructor,
  parent: Constructor
): void {
  const childPrototype = child.prototype;
  if (ObjectGetPrototypeOf(childPrototype) !== nativeParent.prototype) {
    throw new TypeErrorCtor(
      `${child.name} does not extend ${nativeParent.name}.`
    );
  }
  ObjectSetPrototypeOf(childPrototype, parent.prototype);
  ObjectSetPrototypeOf(child, parent);
}

// Puts the TypeScript classes on the runtime's own targets' and events'
// prototype chains, in place of the C++ ones. The global scope's chain ends
// in an EventTarget prototype of its own, which the global's
// WorkerGlobalScope prototype inherits from; the debug audit allows this one
// change to the chain (api/per-isolate-bootstrap-audit.c++). The exposed
// WorkerGlobalScope class extends the C++ EventTarget class, as the others
// do. Performance, which extends EventTarget only under some flags, waits
// for applyCompatFlags().
function reparentNativeClasses(
  EventTarget: Constructor,
  Event: Constructor
): void {
  const native = getNativeConstructors() as unknown as Record<
    keyof NativeEventConstructors,
    Constructor
  >;
  const { workerGlobalScopePrototype } = getGlobalScopePrototypes();
  const constructor = ObjectGetOwnPropertyDescriptor(
    workerGlobalScopePrototype,
    'constructor'
  )?.value as Constructor | undefined;
  if (constructor?.name !== 'WorkerGlobalScope') {
    throw new TypeErrorCtor(
      'The global scope has no WorkerGlobalScope to reparent.'
    );
  }
  ObjectSetPrototypeOf(workerGlobalScopePrototype, EventTarget.prototype);
  reparent(getWorkerGlobalScopeClass(), native.EventTarget, EventTarget);
  reparent(native.AbortSignal, native.EventTarget, EventTarget);
  reparent(native.WebSocket, native.EventTarget, EventTarget);
  reparent(native.ExtendableEvent, native.Event, Event);
}

// AbortSignal and AbortController under TS_ABORT_SIGNAL, as [name, class]
// pairs, and none otherwise.
function getAbortGlobals(): (readonly [string, unknown])[] {
  if (!kTypeScriptAbortSignal) return [];
  const { AbortSignal, AbortController } =
    require('abort/abort-signal') as AbortSignalExports;
  return [
    ['AbortController', AbortController],
    ['AbortSignal', AbortSignal],
  ];
}

// The value events that are globals, as [name, class] pairs.
function getValueEventGlobals(): (readonly [string, unknown])[] {
  const { CloseEvent } = require('events/close-event') as CloseEventExports;
  const { ErrorEvent } = require('events/error-event') as ErrorEventExports;
  const { PromiseRejectionEvent } =
    require('events/promise-rejection-event') as PromiseRejectionEventExports;
  const { MessageEvent } =
    require('events/message-event') as MessageEventExports;
  return [
    ['MessageEvent', MessageEvent],
    ['CloseEvent', CloseEvent],
    ['ErrorEvent', ErrorEvent],
    ['PromiseRejectionEvent', PromiseRejectionEvent],
  ];
}

// Installs the classes where main-post.ts put the C++ ones, whatever the
// flags: on the global scope's prototypes, with all three attributes true.
// Also loads the tables C++ calls (cpp_exports.ts, and under TS_ABORT_SIGNAL
// abort/cpp_exports.ts), which tryGetBootstrapExport() finds only once
// something has required them, and the classes that are not globals
// (open-event.ts), so that they are built before user code runs.
function installEvents(): void {
  const { Event, CustomEvent } = require('events/event') as EventExports;
  const { EventTarget } = require('events/event-target') as EventTargetExports;
  require('events/cpp_exports');
  require('events/open-event');
  if (kTypeScriptAbortSignal) require('abort/cpp_exports');
  const {
    globalPrototype,
    workerGlobalScopePrototype,
    workerGlobalScopeClassPrototype,
  } = getGlobalScopePrototypes();
  replaceClass(workerGlobalScopePrototype, 'EventTarget', EventTarget, true);
  replaceClass(
    workerGlobalScopeClassPrototype,
    'EventTarget',
    EventTarget,
    true
  );
  replaceClass(globalPrototype, 'Event', Event, true);
  replaceClass(globalPrototype, 'CustomEvent', CustomEvent, true);
  replaceClasses(globalPrototype, getValueEventGlobals(), true);
  replaceClasses(globalPrototype, getAbortGlobals(), true);
  reparentNativeClasses(EventTarget, Event);
}

// What main-post.ts does under the flags. Under
// spec_compliant_property_attributes it also defines Event, CustomEvent, the
// value events, AbortSignal, AbortController and EventTarget as own,
// non-enumerable properties of the global, and EventTarget on the global
// scope's prototype too, which this replaces.
function applyCompatFlags(): void {
  const event = require('events/event') as EventExports;
  const eventTarget = require('events/event-target') as EventTargetExports;
  event.applyCompatFlags();
  eventTarget.applyCompatFlags();
  (require('events/open-event') as OpenEventExports).applyCompatFlags();
  (require('events/close-event') as CloseEventExports).applyCompatFlags();
  (require('events/message-event') as MessageEventExports).applyCompatFlags();
  (require('events/error-event') as ErrorEventExports).applyCompatFlags();
  (
    require('events/promise-rejection-event') as PromiseRejectionEventExports
  ).applyCompatFlags();
  if (kTypeScriptAbortSignal) {
    (require('abort/abort-signal') as AbortSignalExports).applyCompatFlags();
  }
  // Under enable_global_performance_classes or
  // enable_nodejs_perf_hooks_module.
  const native = getNativeConstructors() as unknown as Record<
    keyof NativeEventConstructors,
    Constructor
  >;
  if (
    ObjectGetPrototypeOf(native.Performance.prototype) ===
    native.EventTarget.prototype
  ) {
    reparent(native.Performance, native.EventTarget, eventTarget.EventTarget);
  }
  if (
    nativeOps('bootstrap').getCompatFlags()[
      'spec_compliant_property_attributes'
    ] === true
  ) {
    const { globalPrototype } = getGlobalScopePrototypes();
    replaceClass(globalThis, 'Event', event.Event, false);
    replaceClass(globalThis, 'CustomEvent', event.CustomEvent, false);
    replaceClasses(globalThis, getValueEventGlobals(), false);
    replaceClasses(globalThis, getAbortGlobals(), false);
    replaceClass(globalPrototype, 'EventTarget', eventTarget.EventTarget, true);
    replaceClass(globalThis, 'EventTarget', eventTarget.EventTarget, false);
  }
}

export type EventsInstaller = {
  installEvents: typeof installEvents;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  installEvents,
  applyCompatFlags,
};
