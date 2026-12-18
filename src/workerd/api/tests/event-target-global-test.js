// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { deepStrictEqual, strictEqual } from 'node:assert';

const specCompliantPropertyAttributes =
  globalThis.Cloudflare.compatibilityFlags[
    'spec_compliant_property_attributes'
  ] === true;

// EventTarget is on WorkerGlobalScope.prototype whatever the flags. Under
// spec_compliant_property_attributes it is also on
// ServiceWorkerGlobalScope.prototype, and a non-enumerable own property of the
// global, as Web IDL installs an interface.
//
// The global's prototype chain and the exposed WorkerGlobalScope class come
// from different JSG templates, so the global's WorkerGlobalScope prototype is
// a different object from WorkerGlobalScope.prototype. EventTarget is on both.
export const eventTargetGlobal = {
  test() {
    const serviceWorkerGlobalScopePrototype = Object.getPrototypeOf(globalThis);
    const workerGlobalScopePrototype = Object.getPrototypeOf(
      serviceWorkerGlobalScopePrototype
    );
    strictEqual(
      serviceWorkerGlobalScopePrototype.constructor.name,
      'ServiceWorkerGlobalScope'
    );
    strictEqual(
      workerGlobalScopePrototype.constructor.name,
      'WorkerGlobalScope'
    );

    const inherited = {
      value: EventTarget,
      writable: true,
      enumerable: true,
      configurable: true,
    };
    deepStrictEqual(
      Object.getOwnPropertyDescriptor(
        workerGlobalScopePrototype,
        'EventTarget'
      ),
      inherited
    );
    deepStrictEqual(
      Object.getOwnPropertyDescriptor(
        globalThis.WorkerGlobalScope.prototype,
        'EventTarget'
      ),
      inherited
    );
    const onServiceWorkerGlobalScope = Object.getOwnPropertyDescriptor(
      serviceWorkerGlobalScopePrototype,
      'EventTarget'
    );
    const own = Object.getOwnPropertyDescriptor(globalThis, 'EventTarget');
    if (specCompliantPropertyAttributes) {
      deepStrictEqual(onServiceWorkerGlobalScope, inherited);
      deepStrictEqual(own, { ...inherited, enumerable: false });
    } else {
      strictEqual(onServiceWorkerGlobalScope, undefined);
      strictEqual(own, undefined);
    }
    strictEqual(EventTarget.name, 'EventTarget');
  },
};
