# atob() and btoa()

An informal specification of the globals `atob()` and `btoa()` as
implemented in workerd (`src/per_isolate/atob-btoa.ts`), kept in lockstep
with the test suite in this directory. **The tests are the normative
artifact.** The cells run the same modules (`atob-btoa-modules.capnp`):

| Cell | Flags the suite branches on |
| --- | --- |
| `atob-btoa` | none |
| `atob-btoa-opt-in` | `spec_compliant_property_attributes` (`--experimental`) |

`flags.js` reads the flag.

The Web Platform Tests for both functions are `//src/wpt:html/webappapis/atob`.

## Core semantics

- **Placement:** writable, enumerable, configurable data properties of the
  global scope's prototype (`ServiceWorkerGlobalScope.prototype`), `btoa`
  before `atob`, whatever the flags; not own properties of the global
  (`api-surface.js`). They follow the properties JSG registers there, so
  `for...in` over the global visits them after those.
- **Shape:** ordinary functions named `atob` and `btoa`, not constructors,
  with no `prototype`. `length` is 0, or 1 under
  `spec_compliant_property_attributes`. `Function.prototype.toString()`
  gives their source.
- **Receiver:** `undefined`, `null` or the global; anything else throws
  JSG's illegal-invocation `TypeError`, before the argument is looked at
  (`conversions.js`).
- **Argument:** required: without one, a `TypeError` naming parameter 1.
  Otherwise converted with ToString, so `undefined` is `'undefined'`, a
  Symbol throws `TypeError`, and what an object's conversion throws
  propagates as it is. Further arguments are ignored. Code the conversion
  runs (`toString()`, `Symbol.toPrimitive`) has frames of
  `workerd:per-isolate/atob-btoa` between it and the caller, which the
  stack of an error thrown there shows (`errors.js`).
- **`atob()`:** WHATWG Infra's forgiving-base64 decode: ASCII whitespace is
  removed, padding is optional but must be right when present, the bits a
  final character leaves over are discarded, and a length of 1 modulo 4 or
  any other character fails (`decoding.js`). The result has one code unit
  per byte.
- **`btoa()`:** RFC 4648 base64, padded, of the bytes the argument's code
  units are; a code unit above 0xFF fails (`encoding.js`).
- **Errors:** a failure throws a new `DOMException` named
  `InvalidCharacterError` (code 5), with workerd's messages (`helpers.js`),
  shaped as one that script constructs. The stack of every error the
  functions make starts at the caller (`errors.js`).
- **Pollution:** neither function calls or reads anything that user code
  can replace (`pollution.js`).
