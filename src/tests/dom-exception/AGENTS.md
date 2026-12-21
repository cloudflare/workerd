# DOMException

An informal specification of DOMException as implemented in workerd, kept
in lockstep with the test suite in this directory. **The tests are the
normative artifact.** DOMException and its QuotaExceededError subclass are
V8's, from workerd's V8 patch
(`patches/v8/2026-11-23-Implement-DOMException-and-QuotaExceededError.patch`).
The cells run the same modules (`dom-exception-modules.capnp`):

| Cell | Flags |
| --- | --- |
| `dom-exception` | `set_tostring_tag`, `enhanced_error_serialization` |
| `dom-exception-legacy-flags` | `do_not_set_tostring_tag`, `legacy_error_serialization` |
| `dom-exception-opt-in` | as `dom-exception`, plus the dateless WebIDL opt-ins `spec_compliant_property_attributes`, `immutable_api_prototypes` |

DOMException behaves the same under every flag but
`enhanced_error_serialization`, which `flags.js` reads. Every cell needs
`--experimental`, for `service_binding_extra_handlers` (crafted payloads
through `Fetcher.queue()`) and `enable_web_file_system`.

What JavaScript cannot see is pinned in C++: the bytes a DOMException
serializes to, what reading tags 7, 8 and 24 creates and which data reading
tag 24 rejects, the `kj::Exception` it tunnels as and `reportError()`'s
description, and the bytes QuotaExceededError serializes to and what
reading them does, in `api/dom-exception-bootstrap-test.c++`, which runs
with the per-isolate bootstrap. Tags 7 and 8 are what the C++
DOMException class that V8's replaced wrote; values written with them may
persist.

## Core semantics

- **Construction:** `new DOMException(message = '', name = 'Error')`; both
  arguments are converted to strings, the message first, and the second is
  a name, never an options bag. `code` is the legacy code of the name, or 0.
  Calling without `new` throws `TypeError`.
- **Errorness:** `instanceof Error`; the prototype inherits from
  `Error.prototype`; `String(e)` is `Name: message` (`Name` alone for an empty
  message). Attributes are read-only, but own properties defined on an
  instance shadow them.
- **Stack:** every instance has one, its header `Name: message` and its first
  frame the code that constructed it; `Error.prepareStackTrace` and
  `Error.captureStackTrace` apply.
- **Native instances:** tunneled JSG errors, the serializer's
  `DataCloneError`, the default abort and timeout reasons (which also carry
  `retryable: true`) and the file system's errors are instances of the global
  `DOMException`, shaped as constructed ones.
- **Serialization:** tag 24: name, message, its own stack as whatever value
  it holds, or none, and, with `enhanced_error_serialization`, its other own
  string-keyed properties, those that shadow the attributes included, as for
  other errors. A value that refers back to the instance, in its stack or in
  those properties, can't be read: V8 throws `Error: Unable to deserialize
  cloned data.` Subclass instances come back as `DOMException`, but for
  QuotaExceededError's, which serialize as tag 25 with their `quota` and
  `requested` too. Tags 7, 8 and 24 read back as `DOMException`s. Received
  over RPC, one has the local stack, not the sender's.
- **Crossing workers:** thrown from a fetch handler (tunneled through its
  `kj::Exception`) or over RPC, it arrives as a `DOMException` with its name
  and message and `remote: true`; returned over RPC, likewise, with RPC's
  disposer.
