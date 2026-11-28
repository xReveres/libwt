# libwt

WebTransport server and client for Node.js (HTTP/3 over MsQuic). The native addon is
prebuilt and self-contained: no compiler, OpenSSL or MsQuic installation is needed.

```sh
npm install libwt
```

Prebuilt platforms: Linux x64 and arm64 (glibc 2.28 or newer), Node.js 20 or newer.
Elsewhere, build from source and point `LIBWT_NODE_ADDON` at `wt_node.node`; see the
[full documentation](https://github.com/xReveres/libwt/blob/master/docs/node.md).

## Server

```js
const { Server } = require('libwt'); // or: import { Server } from 'libwt';

const server = new Server({
  bindAddress: '127.0.0.1',
  port: 4433,
  certificateFile: 'cert.pem',
  privateKeyFile: 'key.pem',
  path: '/echo',
});
server.on('session', (session) => {
  session.datagrams.readable.pipeTo(session.datagrams.writable).catch(() => {});
});
await server.start();
```

## Client

```js
const { Client } = require('libwt');

const client = new Client({
  url: 'https://127.0.0.1:4433/echo',
  serverCertificateHashes: [{ algorithm: 'sha-256', value: certificateSha256 }],
});
const session = await client.connect(); // rejects with WebTransportError on failure
const writer = session.datagrams.writable.getWriter();
await writer.write(Buffer.from('hello'));
const { value } = await session.datagrams.readable.getReader().read();
console.log('echo', Buffer.from(value).toString());
```

The API mirrors the browser `WebTransport`: `session.closed`, `session.draining`,
`createBidirectionalStream()`, `incomingBidirectionalStreams` and WHATWG streams with
backpressure.

## License

BSD-3-Clause. Third-party notices for the statically linked components (MsQuic,
OpenSSL, ls-qpack, xxHash) are in `THIRD_PARTY.md`.
