// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the entrypoints suite. Each check of one class runs for
// WorkerEntrypoint and WorkflowEntrypoint here, with the request's
// ExecutionContext as `ctx`, and for DurableObject in the Checks Durable
// Object, with its DurableObjectState. Names are explicit (not `export *`) so
// a collision between modules is a load-time SyntaxError instead of a
// silently dropped test.

import { strictEqual } from 'node:assert';
import unsafe from 'workerd:unsafe';
import {
  constructorShape as constructorShapeCheck,
  prototypeShape as prototypeShapeCheck,
  sourceText as sourceTextCheck,
  prototypeProperty as prototypePropertyCheck,
  inspected as inspectedCheck,
  introspection as introspectionCheck,
} from 'shape';
import {
  notConstructed as notConstructedCheck,
  argumentTypes as argumentTypesCheck,
  ctxTypes as ctxTypesCheck,
  errorStacksStartAtTheCaller as errorStacksStartAtTheCallerCheck,
  subclassConstruction as subclassConstructionCheck,
  newTargets as newTargetsCheck,
  wrappedConstructors as wrappedConstructorsCheck,
  unusualArguments as unusualArgumentsCheck,
} from 'construct';
import {
  ownProperties as ownPropertiesCheck,
  setAsByAssignment as setAsByAssignmentCheck,
  setterThrows as setterThrowsCheck,
  newTarget as newTargetCheck,
  notSerializable as notSerializableCheck,
  instanceOf as instanceOfCheck,
  inheritedProperties as inheritedPropertiesCheck,
  unfinishedInstance as unfinishedInstanceCheck,
  prototypeReplaced as prototypeReplacedCheck,
  ordinaryOperations as ordinaryOperationsCheck,
  serializationNames as serializationNamesCheck,
  prototypeChangedLater as prototypeChangedLaterCheck,
  storedInDurableObject as storedInDurableObjectCheck,
} from 'instance';
import {
  derivedConstructors as derivedConstructorsCheck,
  classFeatures as classFeaturesCheck,
  rewiredPrototypes as rewiredPrototypesCheck,
  hasInstanceOverrides as hasInstanceOverridesCheck,
} from 'subclass';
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
  instancesOverRpc as instancesOverRpcCheck,
  unusualExports as unusualExportsCheck,
} from 'dispatch';
import { find } from 'helpers';

export {
  Greeter,
  IndirectGreeter,
  Flow,
  Legacy,
  Checks,
  InstanceReturner,
  RewiredGreeter,
  BaseWorkerEntrypoint,
  BaseWorkflowEntrypoint,
  BaseDurableObject,
} from 'dispatch';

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

export const introspection = perClass('introspection', introspectionCheck);
export const newTargets = perClass('newTargets', newTargetsCheck);
export const wrappedConstructors = perClass(
  'wrappedConstructors',
  wrappedConstructorsCheck
);
export const unusualArguments = perClass(
  'unusualArguments',
  unusualArgumentsCheck
);
export const inheritedProperties = perClass(
  'inheritedProperties',
  inheritedPropertiesCheck
);
export const unfinishedInstance = perClass(
  'unfinishedInstance',
  unfinishedInstanceCheck
);
export const prototypeReplaced = perClass(
  'prototypeReplaced',
  prototypeReplacedCheck
);
export const ordinaryOperations = perClass(
  'ordinaryOperations',
  ordinaryOperationsCheck
);
export const serializationNames = perClass(
  'serializationNames',
  serializationNamesCheck
);
export const prototypeChangedLater = perClass(
  'prototypeChangedLater',
  prototypeChangedLaterCheck
);
export const storedInDurableObject = perClass(
  'storedInDurableObject',
  storedInDurableObjectCheck
);
export const derivedConstructors = perClass(
  'derivedConstructors',
  derivedConstructorsCheck
);
export const classFeatures = perClass('classFeatures', classFeaturesCheck);
export const rewiredPrototypes = perClass(
  'rewiredPrototypes',
  rewiredPrototypesCheck
);
export const hasInstanceOverrides = perClass(
  'hasInstanceOverrides',
  hasInstanceOverridesCheck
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
export const instancesOverRpc = {
  test: (controller, env, ctx) => instancesOverRpcCheck(env, ctx),
};
export const unusualExports = {
  test: (controller, env) => unusualExportsCheck(env),
};

// Only the @all-autogates variant runs the suite through the startup snapshot,
// since only it has STARTUP_SNAPSHOT on. A test cannot read that autogate, so
// this asks for the test autogate, which is also on only in that variant. A
// Worker that cannot be snapshotted starts without one, logging only why, so
// this says when it has. Once STARTUP_SNAPSHOT is on by default, this fails in
// the other variants until it is updated.
export const startedFromSnapshot = {
  test() {
    strictEqual(
      unsafe.startedFromStartupSnapshot(),
      unsafe.isTestAutogateEnabled()
    );
  },
};
