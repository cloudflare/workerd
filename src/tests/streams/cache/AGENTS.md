# Cache API × streams

The Cache API consuming and producing stream bodies under both stream
implementations. **The tests are the normative artifact.** The general
Cache API surface (the requests it sends, headers, vary, purge, errors,
class shapes, spans) is owned by `src/tests/cache/`, which pins it
across cells, and by `src/workerd/api/tests/cache-*`; this suite owns the
STREAMS interaction only.

## Infrastructure

All cells wire `cacheApiOutbound` to a loopback `cache-backend` worker
(cache-backend.js). A cache.put() arrives there as a PUT whose body is
the SERIALIZED HTTP RESPONSE (status line + headers + CRLFCRLF + body);
the backend splits at the header boundary, verifies the continuous
prime-modulus byte pattern over the body, extracts the serialized
head's Content-Length, and records everything. The test worker reads
the record back through its MOCK service binding (/last-put).

## Coverage (parity — no divergences observed)

| Test | Shape |
| --- | --- |
| `putJsValueStreamBody` | value stream of Uint8Array chunks, byte-exact at the backend |
| `putStringChunkBody` | a string chunk stored as its UTF-8 encoding beside a byte chunk, byte-exact at the backend |
| `putJsByteStreamBody` | 64 KiB chunked byte stream |
| `putFixedLengthStreamBody` | FixedLengthStream body; the declared length arrives as a concrete Content-Length in the serialized head |
| `putIdentityStreamBody` | identity body fed by a concurrent writer |
| `putLargeStreamBody` | 1 MiB chunked, byte-exact |
| `putDisturbedBodyRejects` / `putLockedBodyRejects` | TypeError before any backend traffic |
| `putErroringBodyRejects` | source error rejects the put |
| `concurrentClonePuts` | the migrated cache-put-stream-test.js regression: clone + concurrent puts over a live TransformStream body, 1 MiB |
| `matchBodyIsReadableStream` | a HIT body streams out and drains via a reader |

## Compatibility flags

Both main cells pin `streams_enable_constructors` and
`transformstream_enable_standard_constructor`, which the TypeScript
implementation consults as C++ does. `cache-cpp-legacy` and
`cache-ts-legacy` run `concurrentClonePuts` with only `nodejs_compat`,
retaining coverage of the original TransformStream alias. Their
`@all-compat-flags` variants are disabled because that variant would turn
the omitted flags on, selecting the standard TransformStream and duplicating
the main cells.

The backend worker takes no compatibilityDate — wd_test injects
`--compat-date`, and a worker-level date conflicts with it.
