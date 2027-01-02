# Event and CustomEvent

An informal specification of `Event` and `CustomEvent` as implemented in
workerd, kept in lockstep with the test suite in this directory. **The tests
are the normative artifact.** How dispatch reads and changes an event is the
event-target suite's. The cells run the same modules
(`event-modules.capnp`):

| Cell | Implementation | Flags the suite branches on |
| --- | --- | --- |
| `event-cpp` | `api/basics.h` (`Event`), `api/events.h` (`CustomEvent`) | none: the date-gated flags are pinned on |
| `event-cpp-opt-in` | the same | `pedantic_wpt`, `spec_compliant_property_attributes`, `immutable_api_prototypes` (`--experimental`) |
| `event-cpp-legacy` | the same | the date-gated flags pinned off; a second service adds `pedantic_wpt` |
| `event-ts`, `event-ts-opt-in`, `event-ts-legacy` | `src/per_isolate/events/event.ts`, under the `TS_EVENT_TARGET` autogate | as the C++ cell of the same name |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run. The C++ cells' `@all-autogates` variant
leaves `TS_EVENT_TARGET` off.

## Core semantics

- **Construction:** a missing type is a TypeError, but an undefined one is
  `"undefined"`; the type is converted with ToString first. The dictionary
  may be undefined, null or any object, a function included; any other
  value is a TypeError naming `Init` (`CustomEventInit`). A lone surrogate
  in the type is ledger row 4. Its members are
  read once each with [[Get]], in the order `bubbles`, `cancelable`,
  `composed`, then `detail`, and converted with ToBoolean. Further
  arguments are ignored. Called without `new`, the constructors throw JSG's
  TypeError (`construction.js`, `api-surface.js`).
- **A new event:** `target`, `currentTarget` and `srcElement` are
  undefined (`currentTarget` null under `pedantic_wpt`), `timeStamp` is
  always 0, `eventPhase` is `NONE`, and `composedPath()` returns a new
  empty array (`construction.js`).
- **Canceling:** `preventDefault()` sets the canceled flag whether or not
  the event is cancelable, but `defaultPrevented` and `returnValue` only
  report it for a cancelable event. `returnValue` has a setter only under
  `pedantic_wpt`, which cancels on a falsy value (`cancelation.js`).
- **The stop flags:** `stopPropagation()` and `cancelBubble = true` set
  the stop propagation flag, which `cancelBubble` reports;
  `cancelBubble = false` clears it, and its setter takes a missing argument
  as false. `stopImmediatePropagation()` sets the stop immediate
  propagation flag only, so `cancelBubble` stays false
  (`propagation-flags.js`).
- **detail:** returned as given; undefined, not null, when the dictionary
  has none (`custom-event.js`).
- **Shape:** the attributes are enumerable, configurable accessors of
  `Event.prototype` (`detail` of `CustomEvent.prototype`), except
  `isTrusted`, an own data property of each event under `pedantic_wpt`.
  Their names are empty and their lengths 0, and the constructors' lengths
  0, unless `spec_compliant_property_attributes`, which also makes the
  constants non-configurable. `prototype` is writable unless
  `immutable_api_prototypes`. Every member is brand-checked with JSG's
  illegal-invocation TypeError. The prototypes carry
  `Symbol.toStringTag`, the internal-class marker and the inspect hook,
  and the classes are properties of the global scope's prototype, and own
  properties of the global too under `spec_compliant_property_attributes`
  (`api-surface.js`).
- **Subclasses** can override an attribute, and shadow `isTrusted`; an
  event made with `Reflect.construct()` has the new target's prototype
  (`subclassing.js`).
- **Pollution:** an omitted dictionary reads nothing from
  `Object.prototype`, and construction uses no patchable built-in, in
  every cell (`pollution.js`).
- **Elsewhere in the runtime:** events are not serializable, and
  `util.inspect()` shows every attribute. The runtime's events
  (`MessageEvent`, ...) inherit from `Event.prototype`, and `Event`'s
  members take them (`interop.js`).

## Divergence ledger (C++ vs TypeScript)

| # | Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- | --- |
| 1 | assigning a read-only attribute in strict code | TypeError: "Cannot assign to read only property 'type' of object '#<Event>'" | TypeError: "Cannot set property type of #<Event> which has only a getter" | `readOnlyAttributesRejectAssignment` |
| 2 | the attributes without `workers_api_getters_setters_on_prototype` | native data properties, which run the getter on every read and the setter on assignment | data properties for the attributes whose value never changes, accessors for the others | `legacyAttributesAreOwnProperties` |
| 3 | the interface objects of `CustomEvent` and the runtime's events (`MessageEvent`, ...) | inherit from `Function.prototype`, so have none of `Event`'s constants | inherit from `Event` (Web IDL) | `interfaceObjects`, `runtimeEvents` |
| 4 | a lone surrogate in the type | becomes three U+FFFD: the C++ constructors take a `kj::String`, through UTF-8 | kept, as Web IDL's `DOMString` does | `typeWithALoneSurrogate` |

## Compatibility flags

| Flag | Main cells | Unflagged side |
| --- | --- | --- |
| `workers_api_getters_setters_on_prototype` (2022-01-31) | on | the legacy cells: the attributes are own properties of each event, in the reverse of JSG's order, so a subclass cannot override one, and `srcElement` reads the current target (`legacy-instance-properties.js`) |
| `set_tostring_tag` (2024-09-26) | on | the legacy cells: no `Symbol.toStringTag` (`legacy-to-string-tag.js`) |
| `pedantic_wpt` (dateless) | the opt-in cells, and the legacy cells' second service | the main cells |
| `spec_compliant_property_attributes` (experimental) | the opt-in cells | the main cells |
| `immutable_api_prototypes` (dateless) | the opt-in cells | the main cells |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | members, attributes, names and lengths, constants, interface objects, marks, brand checks, `new`, read-only attributes, globals; rows 1, 3 |
| `construction.js` | argument conversion, a new event's attributes; row 4 |
| `cancelation.js` | `preventDefault()`, `defaultPrevented`, `returnValue` |
| `propagation-flags.js` | `stopPropagation()`, `stopImmediatePropagation()`, `cancelBubble` |
| `custom-event.js` | `detail` |
| `subclassing.js` | subclasses of both classes |
| `pollution.js` | a polluted `Object.prototype`, patched built-ins (main and legacy cells) |
| `interop.js` | structured clone, inspection, the runtime's events; row 3 |
| `legacy-instance-properties.js`, `legacy-to-string-tag.js` | the legacy cells; row 2 |
