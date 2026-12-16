// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the entrypoints suite. Each check of one class runs for
// WorkerEntrypoint and WorkflowEntrypoint here, with the request's
// ExecutionContext as `ctx`, and for DurableObject in the Checks Durable
// Object, with its DurableObjectState. Names are explicit (not `export *`) so
// a collision between modules is a load-time SyntaxError instead of a
// silently dropped test.

import {
  constructorShape as constructorShapeCheck,
  prototypeShape as prototypeShapeCheck,
  sourceText as sourceTextCheck,
  prototypeProperty as prototypePropertyCheck,
  inspected as inspectedCheck,
} from 'shape';
import {
  notConstructed as notConstructedCheck,
  argumentTypes as argumentTypesCheck,
  ctxTypes as ctxTypesCheck,
  errorStacksStartAtTheCaller as errorStacksStartAtTheCallerCheck,
  subclassConstruction as subclassConstructionCheck,
} from 'construct';
import {
  ownProperties as ownPropertiesCheck,
  setAsByAssignment as setAsByAssignmentCheck,
  setterThrows as setterThrowsCheck,
  newTarget as newTargetCheck,
  notSerializable as notSerializableCheck,
  instanceOf as instanceOfCheck,
} from 'instance';
import {
  replacedBuiltins as replacedBuiltinsCheck,
  objectPrototypeAccessors as objectPrototypeAccessorsCheck,
} from 'pollution';
import {
  Checks,
  checkDurableObject,
  statelessEntrypoints as statelessEntrypointsCheck,
  workflowEntrypoints as workflowEntrypointsCheck,
  durableObjects as durableObjectsCheck,
} from 'dispatch';
import { find } from 'helpers';

export { Greeter, IndirectGreeter, Flow, Legacy, Checks } from 'dispatch';

const kStateless = [find('WorkerEntrypoint'), find('WorkflowEntrypoint')];

// A test that runs `check` for each class.
function perClass(name, check) {
  Checks.checks[name] = check;
  return {
    async test(controller, env, ctx) {
      for (const entry of kStateless) {
        await check(entry, ctx);
      }
      await checkDurableObject(env, name);
    },
  };
}

export const constructorShape = perClass(
  'constructorShape',
  constructorShapeCheck
);
export const prototypeShape = perClass('prototypeShape', prototypeShapeCheck);
export const sourceText = perClass('sourceText', sourceTextCheck);
export const prototypeProperty = perClass(
  'prototypeProperty',
  prototypePropertyCheck
);
export const inspected = perClass('inspected', inspectedCheck);
export const notConstructed = perClass('notConstructed', notConstructedCheck);
export const argumentTypes = perClass('argumentTypes', argumentTypesCheck);
export const ctxTypes = perClass('ctxTypes', ctxTypesCheck);
export const errorStacksStartAtTheCaller = perClass(
  'errorStacksStartAtTheCaller',
  errorStacksStartAtTheCallerCheck
);
export const subclassConstruction = perClass(
  'subclassConstruction',
  subclassConstructionCheck
);
export const ownProperties = perClass('ownProperties', ownPropertiesCheck);
export const setAsByAssignment = perClass(
  'setAsByAssignment',
  setAsByAssignmentCheck
);
export const setterThrows = perClass('setterThrows', setterThrowsCheck);
export const newTarget = perClass('newTarget', newTargetCheck);
export const notSerializable = perClass(
  'notSerializable',
  notSerializableCheck
);
export const instanceOf = perClass('instanceOf', instanceOfCheck);
export const replacedBuiltins = perClass(
  'replacedBuiltins',
  replacedBuiltinsCheck
);
export const objectPrototypeAccessors = perClass(
  'objectPrototypeAccessors',
  objectPrototypeAccessorsCheck
);

export const statelessEntrypoints = {
  test: (controller, env) => statelessEntrypointsCheck(env),
};
export const workflowEntrypoints = {
  test: (controller, env) => workflowEntrypointsCheck(env),
};
export const durableObjects = {
  test: (controller, env) => durableObjectsCheck(env),
};
