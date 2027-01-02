'use strict';

// WorkerEntrypoint, DurableObject and WorkflowEntrypoint: the base classes
// that cloudflare:workers exports, under the TS_RPC_ENTRYPOINTS autogate. They
// replace the C++ classes in api/workers-module.h, which JSG made. Each
// stores its two arguments as `this.ctx` and `this.env`, and the runtime
// recognizes a Worker's exported class by which of these constructors the
// class's own prototype chain, which `extends` sets, reaches
// (Worker::processEntrypointClass() in io/worker.c++). The module exports the
// classes to the runtime, which reads them by name
// (EntrypointsBootstrap::getClass()): api::getEntrypointClasses() does, and so
// does EntrypointsModule, the cloudflare-internal:workers module that
// cloudflare:workers re-exports.
//
// Each has the shape JSG gives its C++ class, so that a Worker cannot tell
// them apart: a constructor function rather than a class, so that its
// `prototype` is writable unless immutable_api_prototypes, its length 0 unless
// spec_compliant_property_attributes, and it throws JSG's errors, which name
// DurableObject by its C++ name, DurableObjectBase. src/tests/entrypoints/
// runs one suite against both implementations, and its AGENTS.md records
// where they differ.
//
// main-post.ts loads this module as each context is created, before any user
// code runs (in a zygote too, before its snapshot is taken), once the flags
// are known, so it may read them as it loads. The constructors run after user
// code has: they read nothing through a prototype chain or a global that user
// code can replace.

import type { IsObjectHelpers } from './is-object';
import type { RuntimeClassHelpers } from './runtime-class';
import type { SerializationHelpers } from './serialization';

const {
  ErrorCaptureStackTrace,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectGetPrototypeOf,
  ObjectSetPrototypeOf,
  ReflectSet,
  TypeError: TypeErrorCtor,
} = primordials;

const runtimeClass: RuntimeClassHelpers = require('runtime-class');
const { markAsRuntimeClass, removeToStringTagUnlessFlagged, setNameAndLength } =
  runtimeClass;
const serialization: SerializationHelpers = require('serialization');
const { markUncloneable } = serialization;
// What JSG's conversion to its `Object` type accepts: functions too.
const { isObject }: IsObjectHelpers = require('is-object');

const { isDurableObjectState, isExecutionContext } = nativeOps('entrypoints');

const compatFlags = nativeOps('bootstrap').getCompatFlags();

// A TypeError whose stack starts at the code that called `fn`, the function
// throwing it, as that of a native function's error does.
function typeError(message: string, fn: unknown): TypeError {
  const error = new TypeErrorCtor(message);
  ErrorCaptureStackTrace(error, fn);
  return error;
}

// What one class checks, and how JSG's errors name it.
type EntrypointClassSpec = {
  // The class's name in JSG's errors: its C++ name.
  errorName: string;
  // The name of the type `ctx` must have, in JSG's error.
  ctxTypeName: string;
  isCtx: (value: unknown) => boolean;
  // The constructor's own `prototype` as created, before user code can
  // replace it.
  originalPrototype: object;
};

// The body of each constructor: the checks JSG makes before it calls the C++
// constructor, in its order, then what the C++ constructor does.
function construct(
  self: object,
  newTarget: unknown,
  ctor: unknown,
  spec: EntrypointClassSpec,
  ctx: unknown,
  env: unknown
): void {
  const prefix = "Failed to construct '" + spec.errorName + "': ";
  if (newTarget === undefined) {
    throw typeError(
      prefix +
        "Please use the 'new' operator, this object constructor cannot be " +
        'called as a function.',
      ctor
    );
  }
  if (!spec.isCtx(ctx)) {
    throw typeError(
      prefix +
        "constructor parameter 1 is not of type '" +
        spec.ctxTypeName +
        "'.",
      ctor
    );
  }
  if (!isObject(env)) {
    throw typeError(
      prefix + "constructor parameter 2 is not of type 'Object'.",
      ctor
    );
  }
  // V8 makes a JSG instance constructed with the class itself as new.target
  // from the prototype JSG created, even once user code has replaced the
  // constructor's `prototype`. Any other new.target's `prototype` is read.
  const original = spec.originalPrototype;
  if (newTarget === ctor && ObjectGetPrototypeOf(self) !== original) {
    ObjectSetPrototypeOf(self, original);
  }
  // Set, not define, as the C++ constructor's v8::Object::Set() does, so a
  // subclass's accessor runs. Reflect.set() rather than an assignment, which
  // would throw in strict code where the sloppy Set() returns false, as for a
  // getter without a setter.
  ReflectSet(self, 'ctx', ctx);
  ReflectSet(self, 'env', env);
  // An instance of a C++ class without JSG_SERIALIZABLE is not serializable.
  // Marked last: JSG attaches the C++ object only once the constructor has
  // returned, so a subclass's setter above can still copy the instance as a
  // plain object, and one that throws leaves it unmarked.
  markUncloneable(self);
}

const kWorkerEntrypoint: EntrypointClassSpec = {
  errorName: 'WorkerEntrypoint',
  ctxTypeName: 'Object',
  isCtx: isObject,
  // Function declarations are hoisted, so this is the one V8 created.
  originalPrototype: WorkerEntrypoint.prototype,
};

const kDurableObject: EntrypointClassSpec = {
  errorName: 'DurableObjectBase',
  ctxTypeName: 'DurableObjectState',
  isCtx: isDurableObjectState,
  originalPrototype: DurableObject.prototype,
};

const kWorkflowEntrypoint: EntrypointClassSpec = {
  errorName: 'WorkflowEntrypoint',
  ctxTypeName: 'ExecutionContext',
  isCtx: isExecutionContext,
  originalPrototype: WorkflowEntrypoint.prototype,
};

function WorkerEntrypoint(this: object, ctx: unknown, env: unknown): void {
  construct(this, new.target, WorkerEntrypoint, kWorkerEntrypoint, ctx, env);
}

function DurableObject(this: object, ctx: unknown, env: unknown): void {
  construct(this, new.target, DurableObject, kDurableObject, ctx, env);
}

function WorkflowEntrypoint(this: object, ctx: unknown, env: unknown): void {
  construct(
    this,
    new.target,
    WorkflowEntrypoint,
    kWorkflowEntrypoint,
    ctx,
    env
  );
}

// JSG counts the required arguments under spec_compliant_property_attributes.
const kLength =
  compatFlags['spec_compliant_property_attributes'] === true ? 2 : 0;
const kImmutablePrototypes = compatFlags['immutable_api_prototypes'] === true;

// `tag` is the prototype's Symbol.toStringTag, which JSG takes from the C++
// class's name.
function finishClass(
  ctor: { prototype: object },
  name: string,
  tag: string
): void {
  setNameAndLength(ctor, name, kLength);
  markAsRuntimeClass(ctor.prototype, tag);
  removeToStringTagUnlessFlagged(ctor.prototype);
  if (kImmutablePrototypes) {
    ObjectDefineProperty(ctor, 'prototype', {
      __proto__: null,
      writable: false,
    });
  }
}

finishClass(WorkerEntrypoint, 'WorkerEntrypoint', 'WorkerEntrypoint');
finishClass(DurableObject, 'DurableObject', 'DurableObjectBase');
finishClass(WorkflowEntrypoint, 'WorkflowEntrypoint', 'WorkflowEntrypoint');

// Read only by the runtime, by name (EntrypointsBootstrap::getClass()).
module.exports = ObjectFreeze({
  WorkerEntrypoint,
  DurableObject,
  WorkflowEntrypoint,
});
