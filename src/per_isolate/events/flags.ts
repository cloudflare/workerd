'use strict';

// The compatibility flags that Event, CustomEvent and EventTarget follow.
// The events modules read no flags as they load (install.ts adjusts their
// prototypes for the flags afterwards). They read them here instead, when an
// event or a target first needs them, which is never before main-post.ts
// runs: the first call reads the flags, and later calls return the same
// record.

const { ObjectFreeze } = primordials;

class EventFlags {
  // workers_api_getters_setters_on_prototype: Event's attributes are
  // accessors of Event.prototype. Without it they are own properties of each
  // event.
  declare gettersOnPrototype: boolean;
  // pedantic_wpt: isTrusted is an own property of each event, currentTarget
  // is null outside dispatch, and returnValue has a setter.
  declare pedanticWpt: boolean;
  // spec_compliant_property_attributes: Web IDL's function names and
  // lengths, and non-configurable constants.
  declare specCompliantPropertyAttributes: boolean;
  // set_event_target_this: a function listener is called with the target as
  // its receiver. Without it, with the global object.
  declare setEventTargetThis: boolean;
  // dont_substitute_null_on_type_error: a listener of the wrong type throws.
  // Without it, it stands for null.
  declare dontSubstituteNullOnTypeError: boolean;
  // spec_compliant_dispatch_exceptions: dispatchEvent() reports a listener's
  // exception and runs the remaining listeners. Without it, the first
  // exception ends the dispatch and dispatchEvent() throws it.
  declare specCompliantDispatchExceptions: boolean;

  constructor(flags: { readonly [key: string]: boolean }) {
    this.gettersOnPrototype =
      flags['workers_api_getters_setters_on_prototype'] === true;
    this.pedanticWpt = flags['pedantic_wpt'] === true;
    this.specCompliantPropertyAttributes =
      flags['spec_compliant_property_attributes'] === true;
    this.setEventTargetThis = flags['set_event_target_this'] === true;
    this.dontSubstituteNullOnTypeError =
      flags['dont_substitute_null_on_type_error'] === true;
    this.specCompliantDispatchExceptions =
      flags['spec_compliant_dispatch_exceptions'] === true;
    ObjectFreeze(this);
  }
}

let cached: Readonly<EventFlags> | undefined;

function getEventFlags(): Readonly<EventFlags> {
  if (cached === undefined) {
    cached = new EventFlags(nativeOps('bootstrap').getCompatFlags());
  }
  return cached;
}

export type { EventFlags };

export type EventFlagsExports = {
  getEventFlags: typeof getEventFlags;
};

module.exports = {
  getEventFlags,
};
