# alarm-invocation-info

Runs the checks in `checks.js` on the info a Durable Object's `alarm()`
handler is given, from the C++ class (`alarm-invocation-info-cpp`) and from
`src/per_isolate/handlers.ts` under `TS_ALARM_INVOCATION_INFO`
(`alarm-invocation-info-ts`). The alarm's first run throws, so the retry's
info is checked too. Each test reports one check's failures.

The two must not differ in anything a Worker can observe, except
`Function.prototype.toString()`, and that the TypeScript info can be cloned
once a handler sets its prototype to `Object.prototype`
(`cloneWithObjectPrototype`).
