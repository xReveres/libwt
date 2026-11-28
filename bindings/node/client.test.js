'use strict';
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { execFileSync, spawn } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { test, before, after } = require('node:test');
const { Server, Client, Session, Stream } = require('./index');

let directory;
let certFile;
let keyFile;
let certHash;

before(() => {
  directory = fs.mkdtempSync(path.join(os.tmpdir(), 'libwt-node-client-'));
  certFile = path.join(directory, 'cert.pem');
  keyFile = path.join(directory, 'key.pem');
  execFileSync(
    'openssl',
    [
      'req',
      '-x509',
      '-newkey',
      'ec',
      '-pkeyopt',
      'ec_paramgen_curve:P-256',
      '-nodes',
      '-subj',
      '/CN=localhost',
      '-days',
      '1',
      '-keyout',
      keyFile,
      '-out',
      certFile,
    ],
    { stdio: 'ignore' },
  );
  const pem = fs.readFileSync(certFile);
  certHash = crypto.createHash('sha256').update(new crypto.X509Certificate(pem).raw).digest();
});

after(() => {
  if (directory) fs.rmSync(directory, { recursive: true, force: true });
});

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

function once(emitter, event, ms = 5000) {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      emitter.off(event, onEvent);
      reject(new Error(`timed out waiting for '${event}'`));
    }, ms);
    const onEvent = (...args) => {
      clearTimeout(timer);
      resolve(args.length > 1 ? args : args[0]);
    };
    emitter.once(event, onEvent);
  });
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

/** Starts a server and registers cleanup; resolves {server, port, sessions}. */
async function startServer(t, extra = {}) {
  const port = await freePort();
  const server = new Server({
    bindAddress: '127.0.0.1',
    port,
    certificateFile: certFile,
    privateKeyFile: keyFile,
    path: '/echo',
    ...extra,
  });
  server.start();
  t.after(() => server.stop());
  return { server, port };
}

function makeClient(t, port, extra = {}) {
  const client = new Client({
    url: `https://127.0.0.1:${port}/echo`,
    serverCertificateHashes: [{ algorithm: 'sha-256', value: certHash }],
    ...extra,
  });
  t.after(() => client.close());
  return client;
}

/** Connects; resolves {server, client, port, cs, ss} with both sessions. */
async function connected(t, clientExtra = {}) {
  const { server, port } = await startServer(t);
  const client = makeClient(t, port, clientExtra);
  const ssP = once(server, 'session');
  const csP = once(client, 'session');
  client.connect();
  const [cs, ss] = await Promise.all([csP, ssP]);
  return { server, client, port, cs, ss };
}

async function expectFailure(client) {
  let sessionSeen = false;
  client.on('session', () => (sessionSeen = true));
  const failure = once(client, 'failure');
  client.connect();
  const reason = await failure;
  assert.equal(typeof reason, 'string');
  assert.equal(sessionSeen, false);
  return reason;
}

function throwsOnConnect(config) {
  assert.throws(() => new Client(config).connect());
}

test('connect delivers sessions with the request on both sides', async (t) => {
  const { server, port } = await startServer(t);
  const client = makeClient(t, port, { origin: 'https://example.test' });
  const ssP = once(server, 'session');
  const csP = once(client, 'session');
  client.connect();
  const [cs, ss] = await Promise.all([csP, ssP]);
  assert.ok(cs instanceof Session);
  assert.ok(ss instanceof Session);
  assert.equal(cs.request.path, '/echo');
  assert.equal(cs.request.authority, `127.0.0.1:${port}`);
  assert.equal(cs.request.origin, 'https://example.test');
  assert.equal(ss.request.path, '/echo');
  assert.equal(ss.request.origin, 'https://example.test');
  assert.equal(ss.request.authority, `127.0.0.1:${port}`);
  assert.equal(cs.protocolVersion, 'draft14');
  assert.equal(ss.protocolVersion, 'draft14');
  assert.equal(cs.closed, false);
});

test('datagram echo', async (t) => {
  const { cs, ss } = await connected(t);
  ss.on('datagram', (data) => ss.send(data));
  const reply = once(cs, 'datagram');
  const payload = Buffer.from('hello datagram');
  let done = false;
  const sender = (async () => {
    for (let i = 0; i < 20 && !done; ++i) {
      cs.send(payload);
      await sleep(100);
    }
  })();
  try {
    const data = await reply;
    assert.deepEqual(data, payload);
  } finally {
    done = true;
    await sender;
  }
  const max = cs.datagrams.maxDatagramSize;
  assert.ok(max > 0);
  assert.equal(cs.send(Buffer.alloc(max)), 'accepted');
  assert.equal(cs.send(Buffer.alloc(max + 1)), 'too-large');
  cs.close();
  assert.equal(cs.datagrams.maxDatagramSize, 0);
});

test('client-opened bidirectional stream is echoed with fin', async (t) => {
  const { cs, ss } = await connected(t);
  ss.on('stream', (stream) => {
    assert.equal(stream.local, false);
    assert.equal(stream.bidirectional, true);
    stream.on('data', (data) => stream.send(data));
    stream.on('finish', () => stream.finish());
  });
  const stream = cs.openBidirectionalStream();
  assert.ok(stream instanceof Stream);
  assert.equal(stream.local, true);
  assert.equal(stream.bidirectional, true);
  const chunks = [];
  stream.on('data', (data) => chunks.push(data));
  const finished = once(stream, 'finish');
  assert.equal(stream.send(Buffer.from('echo me'), { fin: true }), 'accepted');
  await finished;
  assert.equal(Buffer.concat(chunks).toString(), 'echo me');
});

test('server-opened streams arrive at the client session', async (t) => {
  const { cs, ss } = await connected(t);
  const streams = [];
  cs.on('stream', (stream) => streams.push(stream));
  const uni = ss.openUnidirectionalStream();
  const bi = ss.openBidirectionalStream();
  assert.ok(uni && bi);
  const received = new Promise((resolve) => {
    cs.on('stream', () => streams.length === 2 && resolve());
  });
  // Peers only learn of a stream once data flows.
  uni.send(Buffer.from('u'), { fin: true });
  bi.send(Buffer.from('b'), { fin: true });
  let timer;
  await Promise.race([
    received,
    new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error('timed out waiting for streams')), 5000);
    }),
  ]).finally(() => clearTimeout(timer));
  assert.equal(streams.length, 2);
  for (const stream of streams) assert.equal(stream.local, false);
  assert.deepEqual(streams.map((s) => s.bidirectional).sort(), [false, true]);
});

test('client session.close() closes both sides', async (t) => {
  const { cs, ss } = await connected(t);
  const serverClose = once(ss, 'close');
  const clientClose = once(cs, 'close');
  cs.close();
  await Promise.all([serverClose, clientClose]);
  assert.equal(cs.closed, true);
});

test('server session.close() reaches the client', async (t) => {
  const { client, cs, ss } = await connected(t);
  const sessionClose = once(cs, 'close');
  const clientClose = once(client, 'close');
  ss.close();
  const [, closed] = await Promise.all([sessionClose, clientClose]);
  assert.equal(closed, cs);
});

test('close({ closeCode, reason }) reaches the peer in both directions', async (t) => {
  for (const [closer, other] of [
    ['cs', 'ss'],
    ['ss', 'cs'],
  ]) {
    const sessions = await connected(t);
    const local = once(sessions[closer], 'close');
    const peer = once(sessions[other], 'close');
    sessions[closer].close({ closeCode: 7, reason: 'bye' });
    assert.deepEqual(await local, { cause: 'local', closeCode: 7, reason: 'bye' });
    assert.deepEqual(await peer, { cause: 'peer', closeCode: 7, reason: 'bye' });
  }
});

test('close() without options reports code 0 and an empty reason', async (t) => {
  const { cs, ss } = await connected(t);
  const peer = once(ss, 'close');
  cs.close();
  assert.deepEqual(await peer, { cause: 'peer', closeCode: 0, reason: '' });
});

test('close info reports idle timeout and the stopped endpoint', async (t) => {
  const { server, port } = await startServer(t, { idleTimeoutMs: 500 });
  const client = makeClient(t, port, { idleTimeoutMs: 500 });
  const ssP = once(server, 'session');
  const csP = once(client, 'session');
  client.connect();
  const [cs, ss] = await Promise.all([csP, ssP]);
  const [clientInfo, serverInfo] = await Promise.all([once(cs, 'close'), once(ss, 'close')]);
  assert.equal(clientInfo.cause, 'idle-timeout');
  assert.equal(serverInfo.cause, 'idle-timeout');
  const stopped = await connected(t);
  const info = once(stopped.ss, 'close');
  stopped.server.stop();
  assert.equal((await info).cause, 'endpoint-stopped');
});

test('close() validates its arguments', async (t) => {
  const { cs } = await connected(t);
  for (const closeCode of [-1, 2 ** 32, 1.5, '7'])
    assert.throws(() => cs.close({ closeCode }), RangeError);
  for (const reason of [1, null, {}]) assert.throws(() => cs.close({ reason }), TypeError);
  assert.equal(cs.closed, false);
});

test('drain() makes the peer emit draining once, in both directions', async (t) => {
  for (const [asker, asked] of [
    ['cs', 'ss'],
    ['ss', 'cs'],
  ]) {
    const sessions = await connected(t);
    assert.equal(sessions[asked].draining, false);
    const draining = once(sessions[asked], 'draining');
    let count = 0;
    sessions[asked].on('draining', () => count++);
    sessions[asker].drain();
    await draining;
    assert.equal(sessions[asked].draining, true);
    assert.equal(sessions[asker].draining, false);
    sessions[asker].drain();
    await sleep(200);
    assert.equal(count, 1);
    assert.equal(sessions[asked].closed, false);
  }
});

test('server.shutdown() drains, then closes sessions with the code and refuses new ones', async (t) => {
  const { server, port, client, cs, ss } = await connected(t);
  const events = [once(cs, 'draining'), once(cs, 'close'), once(ss, 'close')];
  const start = Date.now();
  server.shutdown({ timeout: 300, closeCode: 9, reason: 'deploy' });
  assert.ok(Date.now() - start >= 250);
  const [, clientInfo, serverInfo] = await Promise.all(events);
  assert.deepEqual(clientInfo, { cause: 'peer', closeCode: 9, reason: 'deploy' });
  assert.deepEqual(serverInfo, { cause: 'endpoint-stopped', closeCode: 9, reason: 'deploy' });
  assert.equal(cs.draining, true);
  await expectFailure(makeClient(t, port));
});

test('server.shutdown() validates its arguments', async (t) => {
  const { server } = await startServer(t);
  assert.throws(() => server.shutdown({ timeout: -1 }), RangeError);
  assert.throws(() => server.shutdown({ closeCode: 2 ** 32 }), RangeError);
  assert.throws(() => server.shutdown({ reason: 1 }), TypeError);
});

test('path mismatch fails with 403', async (t) => {
  const { port } = await startServer(t);
  const client = makeClient(t, port, { url: `https://127.0.0.1:${port}/nope` });
  const reason = await expectFailure(client);
  assert.match(reason, /403/);
});

test('wrong hash fails; hex string hash works', async (t) => {
  const { port } = await startServer(t);
  const bad = makeClient(t, port, {
    serverCertificateHashes: [{ algorithm: 'sha-256', value: Buffer.alloc(32) }],
  });
  await expectFailure(bad);

  const good = makeClient(t, port, {
    serverCertificateHashes: [{ algorithm: 'sha-256', value: certHash.toString('hex') }],
  });
  const session = once(good, 'session');
  good.connect();
  assert.ok((await session) instanceof Session);
});

test('self-signed certificate without hashes fails', async (t) => {
  const { port } = await startServer(t);
  const client = new Client({ url: `https://127.0.0.1:${port}/echo` });
  t.after(() => client.close());
  await expectFailure(client);
});

test('configuration validation', () => {
  const hash = { algorithm: 'sha-256', value: certHash };
  throwsOnConnect({});
  throwsOnConnect({ url: 'http://x/' });
  throwsOnConnect({
    url: 'https://127.0.0.1:1/echo',
    serverCertificateHashes: [{ algorithm: 'sha-256', value: Buffer.alloc(31) }],
  });
  throwsOnConnect({
    url: 'https://127.0.0.1:1/echo',
    serverCertificateHashes: [{ algorithm: 'sha-256', value: 'abcd' }],
  });
  throwsOnConnect({
    url: 'https://127.0.0.1:1/echo',
    serverCertificateHashes: [{ algorithm: 'md5', value: certHash }],
  });
  assert.doesNotThrow(() => {
    const client = new Client({ url: 'https://127.0.0.1:1/echo', serverCertificateHashes: [hash] });
    client.close();
  });
});

test('connect twice throws; reconnect works after failure and after close', async (t) => {
  const { server, port } = await startServer(t);
  const client = makeClient(t, port);
  const first = once(client, 'session');
  client.connect();
  assert.throws(() => client.connect());
  const cs = await first;
  assert.throws(() => client.connect()); // open

  const closed = once(client, 'close');
  client.close();
  await closed;
  assert.equal(cs.closed, true);

  const second = once(client, 'session');
  client.connect();
  assert.ok((await second) instanceof Session);
  client.close();
  await sleep(100);

  // Failure then reconnect.
  const failing = makeClient(t, port, { url: `https://127.0.0.1:${port}/nope` });
  await expectFailure(failing);
  const again = once(failing, 'failure');
  failing.connect();
  await again;
  void server;
});

test('statistics are bigint counters', async (t) => {
  const { client } = await connected(t);
  const stats = client.statistics();
  assert.equal(typeof stats.sessions_accepted, 'bigint');
  assert.equal(stats.sessions_accepted, 1n);
  for (const value of Object.values(stats)) assert.equal(typeof value, 'bigint');
});

test('a process with a client exits on its own once the session closes', async (t) => {
  const { server, port } = await startServer(t);
  server.on('session', (session) => session.close());
  const script = `
    const { Client } = require(${JSON.stringify(path.join(__dirname, 'index.js'))});
    const client = new Client({
      url: 'https://127.0.0.1:${port}/echo',
      serverCertificateHashes: [{ algorithm: 'sha-256', value: '${certHash.toString('hex')}' }],
    });
    client.connect();
  `;
  const child = spawn(process.execPath, ['-e', script], { stdio: 'inherit', timeout: 10000 });
  const [code, signal] = await once(child, 'exit', 11000);
  assert.deepEqual([code, signal], [0, null]);
});

test('a datagram flood does not starve setImmediate', async (t) => {
  const { server, port } = await startServer(t, { maxPendingDatagrams: 65536 });
  const client = makeClient(t, port, { maxPendingDatagrams: 65536 });
  const ssP = once(server, 'session');
  const csP = once(client, 'session');
  client.connect();
  const [cs, ss] = await Promise.all([csP, ssP]);
  let received = 0;
  let atImmediate = -1;
  ss.on('datagram', () => {
    if (++received === 1) setImmediate(() => (atImmediate = received));
  });
  const payload = Buffer.alloc(16);
  for (let i = 0; i < 20000; ++i) cs.send(payload);
  for (let last = -1; last !== received; await sleep(200)) last = received;
  assert.ok(received > 2048, `only ${received} datagrams arrived`);
  assert.ok(
    atImmediate > 0 && atImmediate < received,
    `setImmediate ran after ${atImmediate} of ${received}`,
  );
});
