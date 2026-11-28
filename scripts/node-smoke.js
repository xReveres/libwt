'use strict';
// Smoke test for an installed libwt package: node scripts/node-smoke.js
// Run it from a directory where `libwt` is installed (not from the repository).
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { execFileSync } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

function freePort() {
  return new Promise((resolve, reject) => {
    const socket = dgram.createSocket('udp4');
    socket.once('error', reject);
    socket.bind(0, '127.0.0.1', () => {
      const { port } = socket.address();
      socket.close(() => resolve(port));
    });
  });
}

async function main() {
  const { Server, Client } = require('libwt');
  const esm = await import('libwt');
  assert.equal(esm.Server, Server);
  assert.equal(esm.default.Client, Client);

  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'libwt-smoke-'));
  try {
    const certificateFile = path.join(dir, 'cert.pem');
    const privateKeyFile = path.join(dir, 'key.pem');
    execFileSync(
      'openssl',
      `req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj /CN=localhost -days 1 -keyout ${privateKeyFile} -out ${certificateFile}`.split(
        ' ',
      ),
      { stdio: 'ignore' },
    );
    const raw = new crypto.X509Certificate(fs.readFileSync(certificateFile)).raw;
    const value = crypto.createHash('sha256').update(raw).digest();
    const port = await freePort();
    const server = new Server({
      bindAddress: '127.0.0.1',
      port,
      certificateFile,
      privateKeyFile,
      path: '/echo',
    });
    const client = new Client({
      url: `https://127.0.0.1:${port}/echo`,
      serverCertificateHashes: [{ algorithm: 'sha-256', value }],
    });
    server.on('session', (session) =>
      session.datagrams.readable.pipeTo(session.datagrams.writable).catch(() => {}),
    );
    await server.start();
    try {
      const session = await client.connect();
      const writer = session.datagrams.writable.getWriter();
      const reader = session.datagrams.readable.getReader();
      // Datagrams are unreliable; resend until the echo arrives.
      const interval = setInterval(() => writer.write(Buffer.from('smoke')).catch(() => {}), 100);
      const timer = setTimeout(() => reader.cancel(new Error('timed out')), 10000);
      try {
        const { value } = await reader.read();
        assert.equal(Buffer.from(value).toString(), 'smoke');
      } finally {
        clearInterval(interval);
        clearTimeout(timer);
      }
    } finally {
      await client.close();
      await server.stop();
    }
    console.log('libwt smoke test passed');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

main().then(
  () => process.exit(0),
  (error) => {
    console.error(error);
    process.exit(1);
  },
);
