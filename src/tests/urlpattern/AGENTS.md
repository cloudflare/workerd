# URLPattern

An informal specification of URLPattern as implemented in workerd, kept in
lockstep with the test suite in this directory. **The tests are the
normative artifact.** The implementation is in `src/per_isolate/urlpattern/`
(see its `AGENTS.md`), over the parser `urlpattern_standard` selects: ada,
or the legacy `jsg::UrlPattern` under `urlpattern_original`. The cells run
the same modules (`urlpattern-modules.capnp`):

| Cell | Parser | Flags the suite branches on |
| --- | --- | --- |
| `urlpattern-standard` | ada | `urlpattern_standard`, `set_tostring_tag` |
| `urlpattern-legacy` | `jsg::UrlPattern` | `urlpattern_original`, `do_not_set_tostring_tag` |
| `urlpattern-opt-in` | ada, with the dateless WebIDL opt-ins | as `urlpattern-standard`, plus `spec_compliant_property_attributes` and `immutable_api_prototypes` (`--experimental`) |

`which-impl.js` reads the flags.

The implementation honors the dated flags above and is otherwise
WebIDL-conformant, whatever the parser. The exception is
`Symbol.toStringTag`, which is writable, as JSG's classes' is, where WebIDL
makes it non-writable.

## Core semantics

- **Parsing:** the standard parser is ada, the legacy one
  `jsg::UrlPattern`; their patterns, quirks included, are pinned as they
  are (`construction.js`). In a pattern string `:` starts a named group and
  `?` makes the part before it optional. The standard parser leaves the
  components after the last one a string names as `*`, and against a
  baseURL the credentials too; the legacy one makes them `''`, and takes a
  baseURL's search and hash as well.
- **Errors:** every standard failure is `TypeError: Failed to construct
  URLPattern` (or `Failed to exec URLPattern` / `Failed to test URLPattern`);
  the legacy parser's messages say what failed. Calling the constructor
  without `new` is the language's TypeError.
- **RegExp flags:** `v` (standard) and `u` (legacy), plus `i` under
  `ignoreCase`.
- **`RegExp.prototype.exec`:** matching uses the builtin, so a patched
  `exec` is never called while matching. Compiling, the standard parser asks
  a protocol pattern that compiles to a RegExp (not `*` or an exact
  protocol) whether it matches each special scheme, through the current
  `RegExp.prototype.exec`: what a patched `exec` returns decides whether the
  pathname compiles as an opaque path's, and what it throws escapes the
  constructor (`pollution.js`). The legacy parser calls nothing while it
  compiles.
- **Inputs:** an object, `null` or `undefined` is a `URLPatternInit`
  (a URL included, read through its getters), whose members are read in
  lexicographic order; anything else a string. Every string is a
  USVString (a lone surrogate becomes U+FFFD), whatever the parser. A
  string input is parsed as a URL; one that does not parse, or a baseURL
  that does not, does not match. An init input is processed as URL
  components; when that fails the standard parser does not match and the
  legacy one throws its message. An init with a baseURL throws.
- **Constructor overloads:** with two arguments, a second that is an
  object, `null` or `undefined` is the options, anything else the baseURL.
  With three, the second is the baseURL, converted to a string whatever its
  type, and the third the options.
- **Results:** `inputs` holds the string input and baseURL, or a copy of
  the init with only the members it has. Groups are named by the pattern's
  names, in its order, wildcards and regexp groups numbered; an unmatched
  optional group is `undefined` (standard) or `''` (legacy). Results, their
  components and the init's copy have their members in lexicographic order,
  and, like the groups, are made without running a setter on
  `Object.prototype` or `Array.prototype` (`results.js`, `pollution.js`).
- **Shape:** WebIDL's member order, accessor names and function lengths,
  and a non-writable `prototype` on the constructor, whatever the flags. The
  legacy parser has no `hasRegExpGroups`. The global is an own,
  non-enumerable property of `globalThis`, not of its prototype
  (`api-surface.js`).
- **Serialization:** a URLPattern throws `DataCloneError: Could not
  serialize object of type "<constructor>".`; results are plain objects.
