# URL and URLSearchParams

An informal specification of URL and URLSearchParams as implemented in
workerd, kept in lockstep with the test suite in this directory. **The tests
are the normative artifact.** The implementation is in `src/per_isolate/url/`
(see its `AGENTS.md`): one facade over two backends, ada under
`url_standard` and `kj::Url` (through `LegacyUrlHandle`, `api/url.h`) under
`url_original`. The cells run the same modules (`url-modules.capnp`):

| Cell | Backend | Flags the suite branches on |
| --- | --- | --- |
| `url-standard` | ada | `url_standard`, `urlsearchparams_delete_has_value_arg`, `set_tostring_tag` |
| `url-standard-legacy-flags` | ada | `url_standard`, `no_urlsearchparams_delete_has_value_arg`, `do_not_set_tostring_tag` |
| `url-legacy` | `kj::Url`, attributes on the prototype | `url_original`, `workers_api_getters_setters_on_prototype`, `set_tostring_tag`, `urlsearchparams_delete_has_value_arg` |
| `url-legacy-instance` | `kj::Url`, attributes on each instance | `url_original`, `workers_api_getters_setters_on_instance`, `do_not_set_tostring_tag`, `no_urlsearchparams_delete_has_value_arg` |
| `url-opt-in` | ada, with the dateless WebIDL opt-ins | as `url-standard`, plus `spec_compliant_property_attributes` and `immutable_api_prototypes` (`--experimental`) |

`which-impl.js` reads the flags.

The implementation honors the dated flags above and is otherwise
WebIDL-conformant, whatever the backend. The exception is
`Symbol.toStringTag`, which is writable on `URL.prototype` and
`URLSearchParams.prototype`, as JSG's classes' is, where WebIDL makes it
non-writable.

## Core semantics

- **Parsing:** the standard backend is ada; the legacy backend is `kj::Url`,
  whose results, quirks included, are pinned as they are (`setters.js`,
  `construction.js`, and the URL test data `kj::Url` passes in
  `legacy-conformance.js`). Legacy constructor errors distinguish `Invalid
  base URL string.`; the standard one says `Invalid URL string.` for
  everything. Under `nodejs_compat`, the standard backend's parse errors
  (the constructor and the `href` setter) also have Node.js's `code`
  `ERR_INVALID_URL` and `input`, plus `base` when one was given, and a
  sequence initializer's entry that isn't a pair has `ERR_INVALID_TUPLE`.
- **Setters:** only `href` throws (`Failed to set the 'href' property on
  'URL': ...`); the others leave the URL unchanged on a value they reject.
  The legacy `host`, `hostname` and `port` setters do not validate. A host
  `kj::Url` cannot stringify, or a path whose `%2E` it decoded, makes
  `href`, `toString()`, `toJSON()` and the `protocol`, `username` and
  `password` setters throw `Invalid hostname when stringifying URL.` or
  `Invalid pathname when stringifying URL.`
- **searchParams** is the same object for the URL's lifetime. The `href`
  and `search` setters reach it, and every mutator, even one that changes
  nothing, reserializes the URL's query (`?a=b%20c` becomes `?a=b+c`).
- **Arguments:** a missing required argument is a TypeError; an explicit
  `undefined` converts to `"undefined"`, `null` to `"null"`. Every string
  argument is a USVString (a lone surrogate becomes U+FFFD).
- **Initializer:** WebIDL's union, whatever the backend: any iterable is a
  sequence, and a non-callable `@@iterator` is a TypeError. A record reads
  each key's descriptor and then its value, and an enumerable Symbol key is
  a TypeError, as WPT's `headers-record.any.js` requires of records. A
  sequence ignores its iterator's final result, a generator's return value
  included (`search-params.js`).
- **`delete()` and `has()`** honor their value argument under
  `urlsearchparams_delete_has_value_arg`, whatever the backend.
- **Shape:** WebIDL's member order, accessor names and function lengths,
  and a non-writable `prototype` on each constructor, whatever the flags.
  `canParse()`, `parse()`, `createObjectURL()` and `revokeObjectURL()`
  exist whatever the backend. In the legacy-instance layout each URL also
  has the attributes as own accessors, in reverse WebIDL order. The
  globals are own, non-enumerable properties of `globalThis`, not of its
  prototype (`api-surface.js`, `inspect.js`).
- **Iteration** is live by index: deleting the current entry skips the next,
  appended entries are visited, and `done` is not sticky. One
  `URLSearchParams Iterator` prototype serves `entries()`, `keys()` and
  `values()`, and `@@iterator` is `entries`. Results are `{ value, done }`
  object literals, so no `Object.prototype` setter runs
  (`iteration.js`, `pollution.js`). `forEach(cb, thisArg)` calls `cb` with
  `thisArg` as the receiver, `null` included.
- **Serialization:** every URL, URLSearchParams and iterator throws
  `DataCloneError`; for a URL or a URLSearchParams, `Could not serialize
  object of type "<constructor>".`
