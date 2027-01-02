# Experimental outbound UDP sockets

Enable `udp_egress` and run workerd with `--experimental`. Use the global
`cloudflare:sockets.connect()` export; outbound service-binding UDP is rejected.
Ingress and egress use BufferSource writes and Uint8Array reads, with one value
per datagram, including empty packets.

```js
import { connect } from 'cloudflare:sockets';
const socket = connect('metrics.example:8125', { protocol: 'udp' });
const writer = socket.writable.getWriter();
try {
  await writer.write(new TextEncoder().encode('requests:1|c'));
} finally {
  writer.releaseLock();
  await socket.close();
}
```

ArrayBuffer, TypedArray and DataView writes send only the view's visible raw
bytes. Writes may precede `opened`; transport use waits for setup and the
Durable Object output gate.

## Limits and errors

Standalone workerd allows 65507 payload bytes per datagram; embedders may enforce
smaller limits. Check the deployment's limit. Limits count `byteLength`, including
only the visible bytes of a slice; text must be measured after encoding. Multiple
valid datagrams may total more than the per-packet limit. Larger packets reject
with RangeError before sending; packets are never split or silently truncated.
The network or destination can impose smaller limits or drop fragmented packets.

Await `writer.write(packet)` for local validation and backpressure. RPC writes
may be pipelined, so transport failures can surface on a later write or close.
A rejected write errors the WritableStream: `writer.closed` and future writes
reject too. Validate sizes first if the stream must remain usable, or close the
socket and create another after failure. Setup failures preserve the same useful
message on `opened`, `closed`, pending writes and `writer.closed`.

## Socket lifetime

`opened` means the routed flow is ready. A successful write means local
acceptance, never destination delivery. No read or reply is required.
`readable` yields independent reply packets; it does not support BYOB readers.
A blocked receive does not prevent sends. Canceling a read or reaching read EOF
leaves sends usable, including writes buffered by a pipe or tee.
UDP has no peer-close notification; `closed` describes local teardown or failure.

Close explicitly when done. `socket.close()` drains accepted writes, including an
already-queued writer close, and rejects on drain failure. It settles `closed`
and releases the outbound flow and DO keepalive, even when draining fails.
Read EOF alone does not settle `closed`; read transport failures reject it.
After a rejected write, handle close's rejection as well.

## `node:dgram`

When `udp_egress` and `nodejs_compat` are enabled, `node:dgram` exports a
working `Socket` and `createSocket()` backed by `cloudflare:sockets.connect()`
with `{ protocol: 'udp' }`. Without `udp_egress`, `node:dgram` keeps its legacy
no-op stubs.

- **Payload limits:** Platform `RangeError` rejections for oversized datagrams
  are reported to `send()` callbacks (or `'error'` events) as `EMSGSIZE`, and
  the underlying flow is discarded so the `dgram.Socket` remains usable for
  subsequent sends.
- **Inbound UDP servers:** With `udp_ingress`, declared `"udp"` sockets in the
  configuration, and `cloudflare:node`'s `connectHandler()`, calling `bind()`
  or `bindSync()` claims a declared listener port and receives inbound
  datagrams via `'message'`. Replies sent to an active inbound peer via
  `socket.send(msg, rinfo.port, rinfo.address)` (or on a `connect()`ed socket)
  leave over that inbound flow from the listening port.
- **Synchronous helpers:** `Socket.prototype.bindSync(options)` and
  `Socket.prototype.connectSync(port, address)` accept numeric IP literals
  without DNS resolution and defer `'listening'` / `'connect'` to `nextTick`.

