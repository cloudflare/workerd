'use strict';

// The objects the runtime passes to a Worker's event handlers, where they
// are TypeScript rather than C++. C++ requires this module the first time it
// needs one in a context (requireBootstrapExport()), so a Worker that never
// handles such an event never loads it. Small handler arguments go here
// rather than in modules of their own. Each is a class with its C++ class's
// name: see "OBJECTS THE RUNTIME HANDS TO USER CODE" in AGENTS.md.

import type { RuntimeClassHelpers } from './runtime-class';
import type { SerializationHelpers } from './serialization';
import type { RecordHelpers } from './webstreams/records';

const {
  ObjectDefineProperty,
  Symbol: SymbolCtor,
  TypeError: TypeErrorCtor,
} = primordials;
const { markAsRuntimeClass, removeToStringTagUnlessFlagged } =
  require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;
const { kNullProtoObject } = require('webstreams/records') as RecordHelpers;

// Passed by this module to the constructors below, so that user code, which
// can reach a constructor as `constructor` of an instance, can't construct
// one, as with a C++ class.
const kConstruct = SymbolCtor('construct');

function checkConstruct(token: unknown): void {
  if (token !== kConstruct) throw new TypeErrorCtor('Illegal constructor');
}

// The descriptor defineDataProperty() defines, reused: ObjectDefineProperty()
// reads it before returning. Its prototype has no properties, so defining it
// reads nothing user code can patch.
const kDataProperty = {
  __proto__: kNullProtoObject,
  value: undefined as unknown,
  writable: false,
  enumerable: true,
  configurable: true,
};

// Defines `key` on `self` as JSG_READONLY_INSTANCE_PROPERTY does: an own
// read-only, enumerable, configurable data property.
function defineDataProperty(self: object, key: string, value: unknown): void {
  kDataProperty.value = value;
  ObjectDefineProperty(self, key, kDataProperty);
  kDataProperty.value = undefined;
}

// The info a Durable Object's alarm() handler is given, under the
// TS_ALARM_INVOCATION_INFO autogate, in place of the C++ AlarmInvocationInfo
// (api/global-scope.h); makeAlarmInvocationInfo() in api/global-scope.c++
// makes it with createAlarmInvocationInfo() below.
export interface AlarmInvocationInfo {
  readonly isRetry: boolean;
  readonly retryCount: number;
  readonly scheduledTime: number;
}

// An expression, so that the class can have the interface's name, which is
// its constructor's name, as the C++ class's is.
// src/tests/alarm-invocation-info/AGENTS.md says how it differs from the C++
// class.
const AlarmInvocationInfoClass = class AlarmInvocationInfo {
  declare readonly scheduledTime: number;
  declare readonly retryCount: number;
  declare readonly isRetry: boolean;

  // `scheduledTime` is the time the alarm was scheduled for, in whole
  // milliseconds since the epoch, and `retryCount` the number of earlier runs
  // whose failure counted against the alarm's retry limit. The attributes
  // are in the order of the C++ instance's own keys.
  constructor(token: unknown, scheduledTime: number, retryCount: number) {
    checkConstruct(token);
    defineDataProperty(this, 'scheduledTime', scheduledTime);
    defineDataProperty(this, 'retryCount', retryCount);
    defineDataProperty(this, 'isRetry', retryCount > 0);
    markUncloneable(this);
  }
};
// The tag and marker JSG puts on the C++ class's prototype.
markAsRuntimeClass(AlarmInvocationInfoClass.prototype, 'AlarmInvocationInfo');
removeToStringTagUnlessFlagged(AlarmInvocationInfoClass.prototype);

function createAlarmInvocationInfo(
  scheduledTime: number,
  retryCount: number
): AlarmInvocationInfo {
  return new AlarmInvocationInfoClass(kConstruct, scheduledTime, retryCount);
}

module.exports = { createAlarmInvocationInfo };
