# Node.js API

Build with `LIBWT_BUILD_NODE=ON` or the `node` preset before requiring
`bindings/node`. The binding is a local CommonJS package named `libwt-local`, marked
`private: true`; there is no npm publication or prebuilt binary installation flow.
TypeScript declarations are in [`index.d.ts`](../bindings/node/index.d.ts).
The module exports `Server` for accepting sessions and `Client` for opening them;
both emit the same `Session` and `Stream` objects.

## Example

Save this in the repository root and run it with Node.js after generating the
[example certificates](building.md#running-the-examples):

```js
'use strict';
const { Server } = require('./bindings/node');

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
  session.on('datagram', (data) => {
    const result = session.send(data);
    if (result !== 'accepted') console.error('Echo send rejected:', result);
  });
  session.on('close', (info) => console.log('Closed', session.id, info.cause, info.closeCode));
});
server.start();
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

Without it, the loader uses `build/bindings/node/wt_node.node` relative to the
repository layout. This variable changes addon discovery, not shared-library
resolution. No other libwt runtime environment variables are read by the binding.

## Server

`Server` extends `EventEmitter`.

| Method                                              | Behavior                                                                                                                                                                                                   |
| --------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `start(): void`                                     | Starts the native server; events wake the event loop, no timer. Repeated calls while running are harmless. Throws on startup failure.                                                                      |
| `stop(): void`                                      | Waits for native shutdown, then polls remaining events. May be called repeatedly.                                                                                                                          |
| `shutdown({ timeout?, closeCode?, reason? }): void` | Blocks like `stop()`: GOAWAY and DRAIN to every session, waits up to `timeout` ms (default 0), closes the rest with `closeCode`/`reason`, then stops. A client in the same process cannot react meanwhile. |
| `ref(): this` / `unref(): this`                     | Whether a started server keeps the process alive (default: yes).                                                                                                                                           |
| `poll(): void`                                      | Drains pending events synchronously. Also useful after failed startup, when nothing was started.                                                                                                           |
| `reloadCertificate(cert, key): void`                | Transactional rotation; throws on failure. Existing sessions remain open.                                                                                                                                  |
| `statistics(): EndpointStatistics`                  | Native totals plus `bridge_dropped_datagrams` and `bridge_dropped_logs`.                                                                                                                                   |

| Event       | Argument                         | When emitted                                                                   |
| ----------- | -------------------------------- | ------------------------------------------------------------------------------ |
| `'session'` | `Session`                        | An accepted session is published                                               |
| `'close'`   | The same `Session`               | That session ends, after its own close event                                   |
| `'log'`     | `{ level, message, sessionId? }` | Native log record at or above `logLevel`; `sessionId` is a bigint when present |

The server's `'close'` event is a **session close notification**, not a separate
server-stopped event. Datagram events belong to sessions. Internal `handle` and
properties are implementation details; application code should use the methods above.

## Client

`Client` extends `EventEmitter` and opens one WebTransport session per QUIC connection.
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
an out-of-range number. `connect()` throws for a malformed `url` and when a connection
is already in progress or open.

| Method                             | Behavior                                                                                                                                       |
| ---------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| `connect(): void`                  | Starts connecting; events wake the event loop. Throws as described above.                                                                      |
| `poll(): void`                     | Drains pending events synchronously.                                                                                                           |
| `close(): void`                    | Closes the connection and delivers pending events. A published session emits its `'close'`; closing before a session exists emits `'failure'`. |
| `statistics(): EndpointStatistics` | Same counters as `Server.statistics()`, including `bridge_dropped_datagrams` and `bridge_dropped_logs`.                                        |

| Event       | Argument                         | When emitted                                                                                                                            |
| ----------- | -------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------- |
| `'session'` | `Session`                        | The session is established                                                                                                              |
| `'close'`   | `Session`                        | That session ends                                                                                                                       |
| `'failure'` | `reason: string`                 | The connection ended without a session: handshake, certificate, SETTINGS, a non-200 response such as 403, or `close()` before a session |
| `'log'`     | `{ level, message, sessionId? }` | Native log record at or above `logLevel`                                                                                                |

The event-loop reference taken by `connect()` is dropped by itself after `'failure'` or the session's
`'close'`, so a client process can exit once the connection has ended. `stream.local`
is true for streams this client opened.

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
'use strict';
const crypto = require('node:crypto');
const fs = require('node:fs');
const { Client } = require('./bindings/node');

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
client.on('failure', (reason) => console.error('Connection failed:', reason));
client.on('session', (session) => {
  session.on('datagram', (data) => console.log('Datagram:', data.toString()));
  session.on('close', () => console.log('Session closed'));

  const sent = session.send(Buffer.from('hello'));
  if (sent !== 'accepted') console.error('Datagram rejected:', sent);

  // The echo example server above answers datagrams only, so this stream is not echoed.
  const stream = session.openBidirectionalStream();
  if (stream === null) {
    console.error('Stream could not be opened');
  } else {
    stream.on('data', (data) => console.log('Stream data:', data.toString()));
    stream.send(Buffer.from('hello over a stream'), { fin: true });
  }
});
client.connect();
process.on('SIGINT', () => client.close());
```

## Session

Instances are created by libwt; `new Session()` is unsupported. `Session` extends
`EventEmitter` and has these properties and methods:

| Member                                       | Meaning                                                                                                                                                                                   |
| -------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `id: bigint`                                 | Read-only identity within the endpoint                                                                                                                                                    |
| `request: Request`                           | Read-only frozen metadata: `authority`, `path`, `origin`, `peerAddress` strings and `peerPort` number                                                                                     |
| `protocolVersion: string`                    | Negotiated WebTransport draft: `draft02`, `draft07` or `draft14`                                                                                                                          |
| `closed: boolean`                            | Native close state; can become true before the queued close event is delivered                                                                                                            |
| `send(data: Buffer): SendResult`             | Copies and queues a payload; accepts a Node `Buffer`                                                                                                                                      |
| `datagrams.maxDatagramSize: number`          | Largest payload `send()` accepts now; may change during the session, 0 when closed or datagrams unavailable                                                                               |
| `close({ closeCode?, reason? }): void`       | Sends CLOSE_WEBTRANSPORT_SESSION and FIN; harmless after close. `closeCode` is a uint32 (`RangeError` otherwise, default 0), `reason` a string (`TypeError` otherwise), cut to 1024 bytes |
| `drain(): void`                              | Sends DRAIN_WEBTRANSPORT_SESSION: asks the peer to end the session; the session stays open                                                                                                |
| `draining: boolean`                          | True once the peer's DRAIN or GOAWAY was delivered as `'draining'`                                                                                                                        |
| `statistics(): SessionStatistics`            | Native counters plus this session's `bridge_dropped_datagrams`                                                                                                                            |
| `transportStatistics(): TransportStatistics` | Live sample with an `available` flag                                                                                                                                                      |

`send()` returns `'accepted'`, `'too-large'`, `'queue-full'`, `'closed'`, or `'error'`, matching
the [C++ send outcomes](api.md#session-operations). Invalid arguments throw.
`'accepted'` does not confirm delivery. `maxPendingDatagrams` controls incoming
bridge events, not this outgoing queue.

Streams are opened with `openBidirectionalStream(): Stream | null` and
`openUnidirectionalStream(): Stream | null` (`null` when the session is closed or MsQuic
refuses). Session events are `'datagram'` with a copied `Buffer`, `'stream'` with a
`Stream` for each stream the peer opens, `'draining'` (once, when the peer sent DRAIN or
GOAWAY; close the session when ready), and `'close'` with `{ cause, closeCode, reason,
transportError? }`. `cause` is `'local'`, `'peer'`, `'peer-stream-ended'`, `'idle-timeout'`,
`'connection-lost'`, `'protocol-error'` or `'endpoint-stopped'` (see
[session end](api.md#session-end)); `closeCode` and `reason` are meaningful for `'local'` and
`'peer'`; `transportError` is a bigint for transport and protocol causes. The endpoint option
`closeTimeoutMs` (default 1000) bounds the wait for the peer's FIN after `close()`.
Retained sessions keep their metadata and counters after shutdown. Sends after
close normally return `'closed'`; transport samples report `available: false`.

## Stream

Instances come from `session.on('stream')` or the open methods. `Stream` extends
`EventEmitter`; semantics follow the [C++ `Stream`](api.md). A stream is an ordered,
reliable byte stream with no message boundaries: chunk boundaries of `'data'` are arbitrary.

| Member                                     | Meaning                                                                                                                                                                                   |
| ------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `id: bigint \| null`                       | QUIC stream id; `null` until MsQuic starts a locally opened stream, then refreshed on access                                                                                              |
| `sessionId: bigint`                        | Owning session's `id`                                                                                                                                                                     |
| `bidirectional`, `local: boolean`          | `local` is true for streams opened by this endpoint (server or client)                                                                                                                    |
| `send(data: Buffer, { fin }?): SendResult` | Copies and queues bytes; `fin: true` finishes the send side. `'accepted'`, `'too-large'` (larger than `streamSendQueueBytes`), `'queue-full'` (wait for `'drain'`), `'closed'`, `'error'` |
| `finish(): SendResult`                     | Sends FIN                                                                                                                                                                                 |
| `reset(code = 0): void`                    | Aborts the send side (RESET_STREAM) with an unsigned 32-bit WebTransport code                                                                                                             |
| `stopSending(code = 0): void`              | Asks the peer to stop sending (STOP_SENDING)                                                                                                                                              |
| `getStatistics(): StreamStatistics`        | Native per-stream counters (`bigint`)                                                                                                                                                     |

Events: `'data'` (`Buffer`), `'drain'` (send queue fell to half its limit after a
`'queue-full'` rejection; repeated notifications before delivery are coalesced), `'finish'`
(peer FIN, after all its data), `'reset'` and `'stopSending'` (peer code, or `undefined`
when it does not map to a WebTransport code), and `'close'` (final event). Listeners for
an incoming stream should be attached synchronously inside the `'stream'` listener;
native handlers are installed before the stream is published, so nothing is lost
before then. Session `'close'` is followed by `'close'` on its remaining streams.
`getStatistics()` and sends remain callable after close (sends return `'closed'`).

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
listeners run on the JavaScript thread. A started server keeps the process alive until
`stop()` is called or `server.unref()` is used (`server.ref()` undoes it, as in
`net.Server`); a client holds the process from `connect()` until `'failure'` or the
session's `'close'`. One dispatch delivers at most 1024 events and continues via
`setImmediate`, so a flood cannot starve timers and I/O.
Event-loop blocking delays delivery and can exhaust bridge capacity.

- Queued datagrams across all sessions are bounded by `maxPendingDatagrams`.
  Overflow drops new incoming bridge events and increments server and session
  `bridge_dropped_datagrams`. Native receive totals still count those datagrams.
- Stream data is never dropped. Each received chunk is copied into the queue. When a
  stream has more than 256 KiB queued, the native data handler is removed (receive is
  paused and QUIC flow control holds the peer; MsQuic re-delivers the data later). The
  next poll that leaves at most 64 KiB queued for it reinstalls the handler. Bytes
  already delivered to the bridge are still queued, so the bound is soft by up to one
  MsQuic receive. Pausing lasts at most until the next poll, so a stalled event loop
  stalls senders rather than losing data or growing memory without bound (per stream).
- Stream lifecycle events (`'drain'`, `'finish'`, `'reset'`, `'stopSending'`, `'close'`,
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

Listeners should handle their own errors. An exception propagates from `poll()`;
when thrown during automatic dispatch it can become an uncaught exception.
The current event is consumed, while later events remain queued for a subsequent
poll. Reentrant polling is deferred until the active dispatch completes.

Unlike native transport callbacks, JavaScript listeners may call `stop()`: they
run after events have crossed the bridge. `stop()` can synchronously invoke
remaining listeners through its final poll.
