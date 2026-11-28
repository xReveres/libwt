# Node.js API

TypeScript declarations are in [`index.d.ts`](../bindings/node/index.d.ts).
The module exports `Server` for accepting sessions and `Client` for opening them; both
produce the same `Session` objects. The API mirrors the browser's
[WebTransport API](https://developer.mozilla.org/docs/Web/API/WebTransport): promises,
WHATWG streams and `WebTransportError`, so client code can be shared between a browser and
Node.js. Events remain only where browsers have no counterpart: `Server` emits `'session'`
and `'log'`, `Client` emits `'log'`. Requires Node.js 20 or newer.

## Installation

```sh
npm install libwt
```

The package works from CommonJS (`require('libwt')`) and ES modules (`import { Server } from
'libwt'`). The native addon is a single self-contained file (libwt, MsQuic and OpenSSL
statically linked, their symbols hidden) delivered by a platform package that npm picks
through `optionalDependencies`, so there are no install scripts and no downloads:

| Package                 | Platform                                   |
| ----------------------- | ------------------------------------------ |
| `libwt-linux-x64-gnu`   | Linux x64, glibc 2.28 or newer, Node 20+   |
| `libwt-linux-arm64-gnu` | Linux arm64, glibc 2.28 or newer, Node 20+ |

The addon uses Node-API 8, so one binary serves every supported Node.js version. On any
other platform (macOS, Windows, Alpine/musl), build from source and set
[`LIBWT_NODE_ADDON`](#environment-variable).

### Building from source

Build with `LIBWT_BUILD_NODE=ON` or the `node` preset and require `bindings/node` from the
checkout. For a self-contained addon like the published one, use the `prebuild` preset
(`cmake --preset prebuild && cmake --build --preset prebuild`); the result is
`build/prebuild/bindings/node/wt_node.node`.

## Example

Save this as `example.mjs` (top-level `await`) in the repository root and run it with Node.js after generating the
[example certificates](building.md#running-the-examples):

```js
import { createRequire } from 'node:module';
const { Server } = createRequire(import.meta.url)('./bindings/node');

const server = new Server({
  bindAddress: '127.0.0.1',
  port: 4433,
  certificateFile: 'build/certs/cert.pem',
  privateKeyFile: 'build/certs/key.pem',
  path: '/echo',
});
server.on('log', (record) => console.error(record.level, record.message));
server.on('session', (session) => {
  console.log('Accepted', session.id, session.request.path);
  session.datagrams.readable.pipeTo(session.datagrams.writable); // Echo datagrams.
  session.closed.then((info) => console.log('Closed', session.id, info.cause, info.closeCode));
});
await server.start();
process.on('SIGINT', () => server.stop());
process.on('SIGTERM', () => server.stop());
```

## Configuration

`new Server(config)` requires a configuration object. `start()` requires certificate
and key paths even though the TypeScript properties are optional for construction.

| Property                            | Default       | Meaning                                                                              |
| ----------------------------------- | ------------- | ------------------------------------------------------------------------------------ |
| `bindAddress`                       | `'127.0.0.1'` | Numeric IPv4 or IPv6 address; '::' is dual-stack                                     |
| `port`                              | `4433`        | UDP port, integer from 0 to 65535                                                    |
| `certificateFile`, `privateKeyFile` | Empty strings | PEM credentials                                                                      |
| `idleTimeoutMs`                     | `30000`       | Connection idle timeout                                                              |
| `handshakeTimeoutMs`                | `5000`        | Handshake idle timeout                                                               |
| `maxConnections`                    | `1024`        | Integer from 1 to 65536                                                              |
| `maxPendingDatagrams`               | `1024`        | Global native-to-JavaScript datagram queue limit, integer from 1 to 65536            |
| `maxIncomingBidirectionalStreams`   | `16`          | Concurrent client-opened bidirectional streams per session, 0 to 65535               |
| `maxIncomingUnidirectionalStreams`  | `16`          | Concurrent client-opened unidirectional streams per session, 0 to 65535              |
| `streamSendQueueBytes`              | `262144`      | Per-stream bound on accepted-but-unsent bytes, 1 to 4294967295                       |
| `logLevel`                          | `'warning'`   | `'error'`, `'warning'`, `'info'` or `'debug'`; less severe records are not delivered |
| `path`                              | `'/echo'`     | Exact request path match                                                             |
| `origin`                            | Empty string  | Exact Origin match; empty disables this filter                                       |
| `authority`                         | Empty string  | Exact authority match; empty disables this filter                                    |

Numeric options must be finite unsigned 32-bit integers, with the additional
bounds above. Explicit `undefined` values are not treated as omitted options.
Admission is synchronous in native code using these filters; there is no JavaScript
`on_request` callback. Filters do not support patterns or URL normalization.

### Environment variable

`LIBWT_NODE_ADDON` overrides the native addon module path. Use an absolute path:

```sh
LIBWT_NODE_ADDON="$PWD/build/custom/bindings/node/wt_node.node" \
  node examples/node-echo.js 4433 build/certs/cert.pem build/certs/key.pem
```

Without it, the loader uses the `libwt-<platform>` package installed for the current
platform, then `build/bindings/node/wt_node.node` relative to the repository layout, and
otherwise throws an error listing the supported platforms. This variable changes addon discovery, not shared-library
resolution. No other libwt runtime environment variables are read by the binding.

## Server

`Server` extends `EventEmitter`; its methods that wait return promises.

| Method                                                       | Behavior                                                                                                                                                                                                                |
| ------------------------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `start(): Promise<void>`                                     | Starts the native server; events wake the event loop, no timer. Repeated calls while running are harmless. Rejects on startup failure.                                                                                  |
| `stop(): Promise<void>`                                      | Waits for native shutdown (a short, blocking wait), then delivers remaining events. May be called repeatedly; waits for a running `shutdown()`.                                                                         |
| `shutdown({ timeout?, closeCode?, reason? }): Promise<void>` | GOAWAY and DRAIN to every session, waits up to `timeout` ms (default 0) for them to end, closes the rest with `closeCode`/`reason`, then stops. Does not block JavaScript, see below. Concurrent calls share a promise. |
| `[Symbol.asyncDispose](): Promise<void>`                     | Same as `stop()`, for `await using`.                                                                                                                                                                                    |
| `ref(): this` / `unref(): this`                              | Whether a started server keeps the process alive (default: yes).                                                                                                                                                        |
| `poll(): void`                                               | Drains pending events synchronously. Also useful after failed startup, when nothing was started.                                                                                                                        |
| `reloadCertificate(cert, key): void`                         | Transactional rotation; throws on failure. Existing sessions remain open.                                                                                                                                               |
| `statistics(): EndpointStatistics`                           | Native totals plus `bridge_dropped_datagrams` and `bridge_dropped_logs`.                                                                                                                                                |

| Event       | Argument                         | When emitted                                                                   |
| ----------- | -------------------------------- | ------------------------------------------------------------------------------ |
| `'session'` | `Session`                        | An accepted session is published                                               |
| `'log'`     | `{ level, message, sessionId? }` | Native log record at or above `logLevel`; `sessionId` is a bigint when present |

A session's end is reported by its `closed` promise, not by a server event.

`shutdown()` waits for sessions to end, which needs JavaScript to keep running (peers
react to the drain, in-process clients too). The native wait therefore runs on the
libuv thread pool (`napi_async_work`) and the event loop continues delivering events;
the promise settles after the final events were delivered. Argument errors reject the
promise. Pass a `timeout` to bound the wait.

## Client

`Client` extends `EventEmitter` (for `'log'`) and opens one WebTransport session per QUIC connection.
It accepts the shared `EndpointConfig` fields (`idleTimeoutMs`, `handshakeTimeoutMs`,
`maxPendingDatagrams`, `maxIncomingBidirectionalStreams`,
`maxIncomingUnidirectionalStreams`, `streamSendQueueBytes`) with the same names and
bounds as the server table above, plus these `ClientConfig` fields:

| Property                  | Meaning                                                                                               |
| ------------------------- | ----------------------------------------------------------------------------------------------------- |
| `url`                     | Required `https://host[:port]/path`; the port defaults to 443                                         |
| `origin`                  | Origin value sent with the session request                                                            |
| `serverCertificateHashes` | Optional pins, described below; when omitted, the system trust store validates the server certificate |

`new Client(config)` throws for invalid fields: a missing `url`, a malformed hash or
an out-of-range number. `connect()` rejects with a plain `Error` for a malformed `url`
and when a connection is already in progress or open.

| Method                             | Behavior                                                                                                                                                  |
| ---------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `connect(): Promise<Session>`      | Starts connecting and resolves with the established session. Rejects with `WebTransportError` (`source: 'session'`) when the connection ends without one. |
| `poll(): void`                     | Drains pending events synchronously.                                                                                                                      |
| `close(): Promise<void>`           | Closes the connection; the session's `closed` resolves with cause `'endpoint-stopped'`. A pending `connect()` rejects.                                    |
| `[Symbol.asyncDispose]()`          | Same as `close()`.                                                                                                                                        |
| `statistics(): EndpointStatistics` | Same counters as `Server.statistics()`, including `bridge_dropped_datagrams` and `bridge_dropped_logs`.                                                   |

The only event is `'log'` (`{ level, message, sessionId? }`, at or above `logLevel`).
`connect()` rejects for handshake and certificate failures, SETTINGS problems, a non-200
response such as 403 (the message names the status), and `close()` before a session exists.
The event-loop reference taken by `connect()` is dropped by itself once the connection
failed or the session closed, so a client process can exit afterwards.

### Server certificate hashes

`serverCertificateHashes` works like the browser's `WebTransport` option. Each entry
is `{ algorithm: 'sha-256', value }`, where `value` is 32 bytes (a `Buffer`,
`ArrayBufferView`, or `ArrayBuffer`) or 64 hexadecimal characters. The SHA-256 of the
server's DER certificate is computed natively with Node's bundled OpenSSL and must
match one entry. Self-signed certificates therefore work only with a pin. To compute
a pin from a PEM certificate:

```js
const crypto = require('node:crypto');
const value = crypto.createHash('sha256').update(new crypto.X509Certificate(pem).raw).digest();
```

### Client example

```js
import crypto from 'node:crypto';
import fs from 'node:fs';
import { createRequire } from 'node:module';
const { Client } = createRequire(import.meta.url)('./bindings/node');

const pem = fs.readFileSync('build/certs/cert.pem', 'utf8');
const client = new Client({
  url: 'https://127.0.0.1:4433/echo',
  serverCertificateHashes: [
    {
      algorithm: 'sha-256',
      value: crypto.createHash('sha256').update(new crypto.X509Certificate(pem).raw).digest(),
    },
  ],
});
client.on('log', (record) => console.error(record.level, record.message));
const session = await client.connect(); // Rejects with WebTransportError on failure.
session.closed.then(() => console.log('Session closed'));

const writer = session.datagrams.writable.getWriter();
await writer.write(new TextEncoder().encode('hello'));
const reader = session.datagrams.readable.getReader();
console.log('Datagram:', Buffer.from((await reader.read()).value).toString());

// The echo example server answers streams too.
const { readable, writable } = await session.createBidirectionalStream();
const out = writable.getWriter();
await out.write(new TextEncoder().encode('hello over a stream'));
await out.close();
for await (const chunk of readable) console.log('Stream data:', Buffer.from(chunk).toString());
await client.close();
```

Apart from `require` and the certificate pin, the same code runs in a browser:
`new WebTransport(url, { serverCertificateHashes })`, `await transport.ready`, and the
same `datagrams` and stream calls.

## Session

Instances are created by libwt; `new Session()` is unsupported. A `Session` is not an
`EventEmitter`; it follows the browser's `WebTransport` object:

| Member                                                                                  | Meaning                                                                                                                                                                                   |
| --------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `id: bigint`                                                                            | Read-only identity within the endpoint                                                                                                                                                    |
| `request: Request`                                                                      | Read-only frozen metadata: `authority`, `path`, `origin`, `peerAddress` strings and `peerPort` number                                                                                     |
| `protocolVersion: string`                                                               | Negotiated WebTransport draft: `draft02`, `draft07` or `draft14`                                                                                                                          |
| `ready: Promise<void>`                                                                  | Already resolved: sessions are published once established. Present so browser code runs unchanged.                                                                                        |
| `closed: Promise<SessionCloseInfo>`                                                     | Resolves when the session ends with `{ cause, closeCode, reason, transportError? }`                                                                                                       |
| `draining: Promise<void>`                                                               | Resolves once the peer sent DRAIN or GOAWAY; close the session when ready                                                                                                                 |
| `datagrams`                                                                             | `{ maxDatagramSize, readable, writable }`, see below                                                                                                                                      |
| `incomingBidirectionalStreams`, `incomingUnidirectionalStreams`                         | `ReadableStream`s of the streams the peer opens                                                                                                                                           |
| `createBidirectionalStream({ sendOrder })`, `createUnidirectionalStream({ sendOrder })` | Promises of `{ readable, writable }` and of a send stream; reject with `WebTransportError` once the session is closed                                                                     |
| `close({ closeCode?, reason? }): void`                                                  | Sends CLOSE_WEBTRANSPORT_SESSION and FIN; harmless after close. `closeCode` is a uint32 (`RangeError` otherwise, default 0), `reason` a string (`TypeError` otherwise), cut to 1024 bytes |
| `drain(): void`                                                                         | Sends DRAIN_WEBTRANSPORT_SESSION: asks the peer to end the session; the session stays open                                                                                                |
| `statistics(): SessionStatistics`                                                       | Native counters plus this session's `bridge_dropped_datagrams`                                                                                                                            |
| `transportStatistics(): TransportStatistics`                                            | Live sample with an `available` flag                                                                                                                                                      |
| `[Symbol.asyncDispose]()`                                                               | `close()`, then waits for `closed`                                                                                                                                                        |

`closed` has `cause` `'local'`, `'peer'`, `'peer-stream-ended'`, `'idle-timeout'`,
`'connection-lost'`, `'protocol-error'` or `'endpoint-stopped'` (see
[session end](api.md#session-end)); `closeCode` and `reason` are meaningful for `'local'` and
`'peer'`; `transportError` is a bigint for transport and protocol causes. The endpoint option
`closeTimeoutMs` (default 1000) bounds the wait for the peer's FIN after `close()`.

**Difference from browsers:** in a browser `closed` rejects with a `WebTransportError` when
the connection is lost or the protocol is violated. Here it always resolves and `cause`
tells what happened, which avoids unhandled rejections from sessions nobody awaits. Code
that must run in both should handle both outcomes (`await session.closed.catch(...)`).
`ready` is likewise always resolved, and failures surface from `client.connect()`.

Retained sessions keep their metadata and counters after shutdown. Transport samples
report `available: false` once closed.

### Datagrams

`session.datagrams.readable` is a `ReadableStream` of `Buffer`s. Each session queues up to
1024 datagrams for it; further ones are dropped (datagrams are unreliable) and counted in
`bridge_dropped_datagrams`. A stream nobody reads therefore holds a bounded amount.
`writable` accepts any `Uint8Array` or `ArrayBuffer`. Like browsers it does not report
delivery and drops datagrams that are too large or find the send queue full; the session's
`send_rejected_too_large` and `send_rejected_queue_full` count them. `maxDatagramSize` is the
largest payload sent now; it can change during the session and is 0 when closed. Writing
after the session ended rejects with a `WebTransportError`.

### Streams

A stream is an ordered, reliable byte stream with no message boundaries; chunk boundaries
are arbitrary. Streams are WHATWG streams, so `pipeTo()`, `for await`, `tee()` and
`Duplex.fromWeb()` work:

```js
const { readable, writable } = await session.createBidirectionalStream();
await new Response('payload').body.pipeTo(writable);
for await (const chunk of readable) console.log(chunk.length);

// Classic Node streams: pipeline(), Readable.from(), ...
const duplex = Duplex.fromWeb(await session.createBidirectionalStream());
```

Peers only learn of a stream when its first bytes arrive, as in browsers.

`WebTransportReceiveStream` (a `ReadableStream` of `Buffer`s) and `WebTransportSendStream`
(a `WritableStream`) add:

| Member                                  | Meaning                                                                                                                                                                                       |
| --------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `sendOrder: number \| null`             | Like browsers: larger is sent first when streams compete; no `sendGroup`. Maps to MsQuic's uint16 priority as `clamp(sendOrder, -32767, 32768) + 32767`; `null` and 0 are the default (32767) |
| `getStats(): Promise<StreamStatistics>` | Native per-stream counters (`bigint`, snake_case; not the browser's field names)                                                                                                              |
| `id: bigint \| null`                    | QUIC stream id; `null` until MsQuic starts a locally opened stream. Not in browsers.                                                                                                          |

- **Receive backpressure:** a `WebTransportReceiveStream` queues up to 256 KiB. While it is
  full, native receive is paused (the same pause as the bridge's own bound, see below), QUIC
  flow control holds the peer, and reading resumes it.
- **Send backpressure:** a `write()` settles once the native queue accepted the bytes. On
  `'queue-full'` it waits for the native drain notification and retries; chunks larger than
  the limit (`streamSendQueueBytes`) are split. `close()` sends FIN.
- **Errors:** `writable.abort(reason)` resets the stream and `readable.cancel(reason)` sends
  STOP_SENDING, with `reason.streamErrorCode` (a uint32) when `reason` is a
  `WebTransportError`, otherwise 0. A reset or STOP_SENDING from the peer errors the
  matching side with `WebTransportError` (`source: 'stream'`, its `streamErrorCode`, or
  `null` when the code does not map to a WebTransport code). A session that ends errors
  streams that are still open with `source: 'session'`. The incoming stream lists close
  when the session closes.

`WebTransportError` is a `DOMException` subclass (`name: 'WebTransportError'`) with
`source: 'stream' | 'session'` and `streamErrorCode: number | null`. Unlike browsers the
code is a uint32 rather than 0 to 255.

Server and session statistics gain the `streams_*`, `active_streams` and `stream_*`
fields documented under [statistics](api.md#statistics); they are snake_case `bigint`s
like the rest.

All statistics integer fields, including transport fields, are JavaScript `bigint`.
Only `available` is boolean. See [statistics semantics](api.md#statistics) for units
and counter meanings. For JSON logging, convert bigints explicitly:

```js
const json = JSON.stringify(server.statistics(), (_, value) =>
  typeof value === 'bigint' ? value.toString() : value,
);
console.log(json);
```

## Event delivery and queue limits

Native callbacks copy events into a mutex-protected queue and wake the JavaScript thread
through one threadsafe function per endpoint (one wake-up per batch, no polling timer);
the events settle promises, feed streams and emit `'session'` and `'log'` on the JavaScript
thread. A started server keeps the process alive until
`stop()` is called or `server.unref()` is used (`server.ref()` undoes it, as in
`net.Server`); a client holds the process from `connect()` until the connection
failed or the session closed. One dispatch delivers at most 1024 events and continues via
`setImmediate`, so a flood cannot starve timers and I/O.
Event-loop blocking delays delivery and can exhaust bridge capacity.

- Queued datagrams across all sessions are bounded by `maxPendingDatagrams`.
  Overflow drops new incoming bridge events and increments server and session
  `bridge_dropped_datagrams`. Native receive totals still count those datagrams. A second
  bound applies in JavaScript: `datagrams.readable` holds 1024 datagrams per session and
  drops (and counts in the same statistic) beyond that.
- Stream data is never dropped. Each received chunk is copied into the queue. When a
  stream has more than 256 KiB queued, the native data handler is removed (receive is
  paused and QUIC flow control holds the peer; MsQuic re-delivers the data later). The
  next poll that leaves at most 64 KiB queued for it reinstalls the handler. JavaScript
  can also hold a stream paused: a `WebTransportReceiveStream` whose queue is full does so
  until it is read, so a slow consumer stalls the sender instead of growing memory. Bytes
  already delivered to the bridge are still queued, so the bound is soft by up to one
  MsQuic receive. Pausing lasts at most until the next poll, so a stalled event loop
  stalls senders rather than losing data or growing memory without bound (per stream).
- Stream lifecycle events (drain, finish, reset, stop-sending, close,
  and incoming-stream notifications) are never dropped and are not counted against the
  lifecycle capacity: they are few per stream and streams are bounded per session by
  `maxIncoming*Streams`. A client stream arriving for a session that is not exposed to
  JavaScript is reset by the bridge. `'drain'` notifications are coalesced.
- Logs have a separate limit of 256 queued records; overflow increments
  `bridge_dropped_logs`.
- Lifecycle capacity is `2 * maxConnections + 64`. Each published session reserves
  room for both creation and close events. If reservation fails, the newly accepted
  native session is closed without being exposed to JavaScript.
- These limits apply to the native bridge. `poll()` moves a batch into JavaScript,
  where unprocessed events can remain pending if a listener throws.

Exceptions thrown while dispatching an event propagate from `poll()`; during automatic
dispatch they can become uncaught exceptions. The current event is consumed, while later
events remain queued for a subsequent poll. Reentrant polling is deferred until the active
dispatch completes. `'session'` and `'log'` listeners should handle their own errors.

`stop()` may be called from `'session'` listeners and promise callbacks: they run after
events have crossed the bridge. `stop()` synchronously delivers the remaining events
through its final poll.
