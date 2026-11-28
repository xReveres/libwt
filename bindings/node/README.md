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
  session.on('datagram', (data) => session.send(data));
});
server.start();
```

## Client

```js
const { Client } = require('libwt');

const client = new Client({
  url: 'https://127.0.0.1:4433/echo',
  serverCertificateHashes: [{ algorithm: 'sha-256', value: certificateSha256 }],
});
client.on('session', (session) => {
  session.on('datagram', (data) => console.log('echo', data.toString()));
  session.send(Buffer.from('hello'));
});
client.on('failure', (reason) => console.error(reason));
client.connect();
```

## License

BSD-3-Clause. Third-party notices for the statically linked components (MsQuic,
OpenSSL, ls-qpack, xxHash) are in `THIRD_PARTY.md`.
