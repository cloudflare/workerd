# R2-SDK stream consumption patterns

R2's SDK consumes workerd streams through readAtLeast-driven BYOB
loops, tees, Request clones, and TextDecoderStream. This suite pins
those real-world shapes against both implementations, migrated
wholesale from streams-r2-patterns-test.js. **The tests are the
normative artifact.**

## Divergence ledger (C++ vs TypeScript)

The readAtLeast tail rows all follow the C++ tail contract: a close
below the minimum folds the available bytes into a done=false result
and a follow-up read resolves done. The remaining divergences are the
tee byobRequest model (row 2) and how much an identity-stream
readAtLeast takes once its minimum is met (row 5, intentional).

The Flag off column is what the TypeScript implementation does with
`spec_compliant_streams` off, as the `-ts-compat` cell pins it; the
TypeScript column is the flag on. "as C++" means it reproduces the C++
column.

| # | Pattern | C++ | TypeScript | Flag off | Pinned in |
| --- | --- | --- | --- | --- | --- |
| 1 | readAtLeast(min) when close arrives below min | folds the available bytes into a done=false result, then a done read | same (deferred end-of-data settlement; readable-byte ledger #12/#19) | no divergence | `byobReadAtLeastAutomatic`, `closedByobTeeOnStart` (both tee branches) |
| 2 | tee pulls and `c.byobRequest` | tee pulls carry a byobRequest (atLeast/freshness asserted when present) | tee-driven pulls present a NULL byobRequest to a source that does not set `autoAllocateChunkSize` (readable-byte ledger #47) — ACCEPTED DIVERGENCE: such a source must be null-tolerant (check `c.byobRequest`, enqueue() as the fallback); with that supported pattern the tee shapes are PARITY, tail included | as C++ | `byobReadAtLeastTee`, `byobReadAtLeastTeeComplex1/2/3` (all four demonstrate the supported dual-path source) |
| 3 | identity-stream readAtLeast tail | trailing below-min remainder delivered done=false, then 0-length done (the tail contract) | same | no divergence | `identityTransformStreamReadAtLeast`, tee complex variants (r3 done flag) |
| 4 | chained identity→byte-stream readAtLeast consumption (the R2 body pump shape) | full 5000-byte body in 102-byte minimums | same | no divergence | `partiallyFilledByobAtLeast` |
| 5 | identity-stream readAtLeast over queued writes smaller than the minimum | stops at the minimum: `readAtLeast(2, 4 bytes)` over 1-byte writes takes 2 | takes the minimum, then everything already written, up to the view (identity ledger #22): the same read takes all 4 | as C++ | `identityTransformReadAtLeast`, `fixedLengthStreamReadAtLeast` |

Parity worth noting: manual `byobRequest.atLeast` handling on a DIRECT
byob reader (`byobReadAtLeastManual` — byobRequest is synthesized for
direct reads under both), Request clone BYOB consumption
(`requestCloneByob`), TextDecoderStream over a Request body
(`textDecoderStreamRequest`).
