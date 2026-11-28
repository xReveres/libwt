'use strict';
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const dgram = require('node:dgram');
const { execFileSync, spawn } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { Duplex, Readable, Writable } = require('node:stream');
const { pipeline } = require('node:stream/promises');
const { test: nodeTest, before, after } = require('node:test');
const {
  Server,
  Client,
  Session,
  WebTransportError,
  WebTransportReceiveStream,
  WebTransportSendStream,
} = require('./index');

const test = (name, fn) => nodeTest(name, { timeout: 60000 }, fn);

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

/** Rejects when `promise` does not settle in time, so a missing event fails fast. */
function within(promise, ms = 5000) {
  let timer;
  return Promise.race([
    promise,
    new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error('timed out')), ms);
    }),
  ]).finally(() => clearTimeout(timer));
}

const pending = (promise, ms = 150) =>
  Promise.race([promise.then(() => false), sleep(ms).then(() => true)]);

async function readAll(readable) {
  const chunks = [];
  for await (const chunk of readable) chunks.push(chunk);
  return Buffer.concat(chunks);
}

async function first(readable) {
  const reader = readable.getReader();
  try {
    const { value, done } = await within(reader.read());
    assert.equal(done, false);
    return value;
  } finally {
    reader.releaseLock();
  }
}

/** Reads until the stream ends or errors; resolves with the error, or undefined. */
async function readError(readable) {
  try {
    for await (const chunk of readable) void chunk;
  } catch (error) {
    return error;
  }
}

function isStreamError(code) {
  return (error) =>
    error instanceof WebTransportError &&
    error.source === 'stream' &&
    error.streamErrorCode === code;
}

/** Echoes every incoming bidirectional stream with pipeTo(). */
function echoStreams(session) {
  (async () => {
    for await (const { readable, writable } of session.incomingBidirectionalStreams)
      readable.pipeTo(writable).catch(() => {});
  })().catch(() => {});
}

/** Starts a server and registers cleanup; resolves {server, port}. */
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
  await server.start();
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
async function connected(t, serverExtra = {}, clientExtra = {}) {
  const { server, port } = await startServer(t, serverExtra);
  const client = makeClient(t, port, clientExtra);
  const ssP = once(server, 'session');
  const cs = await client.connect();
  return { server, client, port, cs, ss: await ssP };
}

test('connect resolves with sessions that carry the request on both sides', async (t) => {
  const { server, port } = await startServer(t);
  const client = makeClient(t, port, { origin: 'https://example.test' });
  const ssP = once(server, 'session');
  const csP = client.connect();
  assert.ok(csP instanceof Promise);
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
  await cs.ready;
  await ss.ready;
  assert.equal(await pending(cs.closed), true);
  assert.equal(typeof cs.id, 'bigint');
});

test('datagrams.readable and writable echo, drop oversized ones and end with the session', async (t) => {
  const { cs, ss } = await connected(t);
  ss.datagrams.readable.pipeTo(ss.datagrams.writable).catch(() => {});
  const writer = cs.datagrams.writable.getWriter();
  const reader = cs.datagrams.readable.getReader();
  const reply = reader.read();
  const payload = Buffer.from('hello datagram');
  let done = false;
  const sender = (async () => {
    for (let i = 0; i < 20 && !done; ++i) {
      await writer.write(payload);
      await sleep(100);
    }
  })();
  try {
    const { value } = await reply;
    assert.deepEqual(value, payload);
  } finally {
    done = true;
    await sender;
  }
  const max = cs.datagrams.maxDatagramSize;
  assert.ok(max > 0);
  const before = cs.statistics();
  await writer.write(Buffer.alloc(max));
  await writer.write(Buffer.alloc(max + 1)); // Dropped, like in browsers.
  await writer.write(new Uint8Array(4)); // Any Uint8Array works.
  const after = cs.statistics();
  assert.equal(after.datagrams_sent - before.datagrams_sent, 2n);
  assert.equal(after.send_rejected_too_large - before.send_rejected_too_large, 1n);
  cs.close();
  const pendingRead = reader.read();
  assert.equal((await cs.closed).cause, 'local');
  assert.equal((await pendingRead).done, true);
  assert.equal(cs.datagrams.maxDatagramSize, 0);
  await assert.rejects(writer.write(Buffer.alloc(1)), (error) => error.source === 'session');
});

test('unread datagrams queue up to a bound and the rest is dropped and counted', async (t) => {
  const { cs, ss } = await connected(
    t,
    { maxPendingDatagrams: 65536 },
    { maxPendingDatagrams: 65536 },
  );
  const writer = cs.datagrams.writable.getWriter();
  const payload = Buffer.alloc(16);
  for (let i = 0; i < 4000; ++i) writer.write(payload);
  let last = -1n;
  for (let stats; last !== (stats = ss.statistics()).datagrams_received; await sleep(200))
    last = stats.datagrams_received;
  await sleep(100);
  const stats = ss.statistics();
  assert.ok(stats.datagrams_received > 1100n, `only ${stats.datagrams_received} arrived`);
  const queued = (await readAll(ss.datagrams.readable.pipeThrough(stopWhenIdle()))).length / 16;
  assert.ok(queued <= 1024, `${queued} datagrams were queued`);
  assert.equal(BigInt(queued), stats.datagrams_received - stats.bridge_dropped_datagrams);
  assert.ok(stats.bridge_dropped_datagrams > 0n);
});

/** Ends a readable once nothing arrives for a while (the stream itself stays open). */
function stopWhenIdle(ms = 300) {
  let timer;
  return new TransformStream({
    start(controller) {
      timer = setTimeout(() => controller.terminate(), ms);
    },
    transform(chunk, controller) {
      clearTimeout(timer);
      controller.enqueue(chunk);
      timer = setTimeout(() => controller.terminate(), ms);
    },
  });
}

test('client-opened bidirectional stream is echoed with fin', async (t) => {
  const { cs, ss } = await connected(t);
  echoStreams(ss);
  const bidirectional = await cs.createBidirectionalStream();
  assert.ok(bidirectional.readable instanceof WebTransportReceiveStream);
  assert.ok(bidirectional.writable instanceof WebTransportSendStream);
  const writer = bidirectional.writable.getWriter();
  await writer.write(Buffer.from('echo '));
  await writer.write(new TextEncoder().encode('me'));
  await writer.close();
  assert.equal((await readAll(bidirectional.readable)).toString(), 'echo me');
  const stats = await bidirectional.writable.getStats();
  assert.equal(stats.bytes_sent, 7n);
  assert.equal((await bidirectional.readable.getStats()).bytes_received, 7n);
});

test('pipeTo echoes 10 MB through a bidirectional stream with a matching checksum', async (t) => {
  const { cs, ss } = await connected(t);
  echoStreams(ss);
  const { readable, writable } = await cs.createBidirectionalStream();
  const size = 10 * 1024 * 1024;
  const sent = crypto.createHash('sha256');
  let produced = 0;
  const source = new ReadableStream({
    pull(controller) {
      if (produced >= size) return controller.close();
      const chunk = crypto.randomBytes(Math.min(100000, size - produced));
      produced += chunk.length;
      sent.update(chunk);
      controller.enqueue(chunk);
    },
  });
  const upload = source.pipeTo(writable);
  const received = crypto.createHash('sha256');
  let total = 0;
  for await (const chunk of readable) {
    received.update(chunk);
    total += chunk.length;
  }
  await upload;
  assert.equal(total, size);
  assert.equal(received.digest('hex'), sent.digest('hex'));
});

test('a slow reader pauses native receive and slows the sender down', async (t) => {
  const { cs, ss } = await connected(
    t,
    { streamSendQueueBytes: 65536 },
    { streamSendQueueBytes: 65536 },
  );
  const { writable } = await cs.createBidirectionalStream();
  const writer = writable.getWriter();
  const chunk = Buffer.alloc(32 * 1024, 7);
  const total = 64 * 1024 * 1024;
  let acknowledged = 0;
  const upload = (async () => {
    for (let sent = 0; sent < total; sent += chunk.length) {
      await writer.write(chunk);
      acknowledged += chunk.length;
    }
    await writer.close();
  })();
  const { readable } = await first(ss.incomingBidirectionalStreams);
  await sleep(1500); // Nobody reads yet.
  const stalled = acknowledged;
  const queued = (await readable.getStats()).bytes_received;
  assert.ok(stalled < total, 'the sender was not slowed down');
  assert.ok(queued < 32n * 1024n * 1024n, `${queued} bytes were buffered unread`);
  // Another second without reading must not buffer more.
  await sleep(500);
  assert.equal((await readable.getStats()).bytes_received, queued);
  let received = 0;
  for await (const part of readable) received += part.length;
  await upload;
  assert.equal(received, total);
  assert.equal((await cs.statistics()).stream_queued_bytes, 0n);
});

test('writes larger than the send queue are split and wait for the native drain', async (t) => {
  const { cs, ss } = await connected(
    t,
    { streamSendQueueBytes: 4096 },
    { streamSendQueueBytes: 4096 },
  );
  const received = [];
  (async () => {
    for await (const { readable } of ss.incomingBidirectionalStreams)
      received.push(readAll(readable));
  })();
  const data = crypto.randomBytes(1024 * 1024);
  const send = async () => {
    const { writable } = await cs.createBidirectionalStream();
    const writer = writable.getWriter();
    await writer.write(data); // 256 times the queue limit.
    await writer.close();
  };
  await send();
  const stats = cs.statistics();
  assert.ok(stats.stream_send_rejected_queue_full > 0n);
  assert.equal(stats.stream_send_errors, 0n);
  // The first write learns the limit; later ones are not rejected as too large.
  await send();
  assert.equal(
    cs.statistics().stream_send_rejected_too_large,
    stats.stream_send_rejected_too_large,
  );
  await sleep(100);
  const results = await within(Promise.all(received));
  assert.equal(results.length, 2);
  for (const result of results) assert.deepEqual(result, data);
});

test('sendOrder getter, setter and creation option', async (t) => {
  const { cs } = await connected(t);
  const uni = await cs.createUnidirectionalStream({ sendOrder: 5 });
  assert.equal(uni.sendOrder, 5);
  uni.sendOrder = -(2 ** 40);
  assert.equal(uni.sendOrder, -(2 ** 40));
  uni.sendOrder = null;
  assert.equal(uni.sendOrder, null);
  assert.throws(() => (uni.sendOrder = 'x'), TypeError);
  const bidi = await cs.createBidirectionalStream({ sendOrder: 2 ** 40 });
  assert.equal(bidi.writable.sendOrder, 2 ** 40);
  assert.equal((await cs.createUnidirectionalStream()).sendOrder, null);
});

test('a higher sendOrder finishes first when two streams compete', async (t) => {
  const { cs, ss } = await connected(t, {}, { streamSendQueueBytes: 4 << 20 });
  const trials = 6;
  let highFirst = 0;
  for (let i = 0; i < trials; ++i) {
    const finished = [];
    const low = (await cs.createUnidirectionalStream({ sendOrder: -100 })).getWriter();
    const high = (await cs.createUnidirectionalStream({ sendOrder: 100 })).getWriter();
    await Promise.all([low.write(Buffer.alloc(2 << 20, 1)), high.write(Buffer.alloc(2 << 20, 2))]);
    await Promise.all([low.close(), high.close()]);
    for (let n = 0; n < 2; ++n)
      readAll(await first(ss.incomingUnidirectionalStreams)).then((data) => finished.push(data[0]));
    while (finished.length < 2) await sleep(10);
    highFirst += finished[0] === 2;
  }
  assert.ok(highFirst >= 4, `high finished first in ${highFirst}/${trials}`);
});

test('writing to a stream after the session ended rejects', async (t) => {
  const { cs } = await connected(t);
  const { writable } = await cs.createBidirectionalStream();
  const writer = writable.getWriter();
  await writer.write(Buffer.from('x'));
  cs.close();
  await cs.closed;
  await assert.rejects(writer.closed, WebTransportError);
  await assert.rejects(writer.write(Buffer.from('y')), WebTransportError);
  await assert.rejects(cs.createBidirectionalStream(), (error) => error.source === 'session');
  await assert.rejects(cs.createUnidirectionalStream(), WebTransportError);
});

test('for await over incoming streams of both kinds, server-opened', async (t) => {
  const { cs, ss } = await connected(t);
  const uni = await ss.createUnidirectionalStream();
  assert.ok(uni instanceof WebTransportSendStream);
  const bi = await ss.createBidirectionalStream();
  // Peers only learn of a stream once data flows.
  const uniWriter = uni.getWriter();
  await uniWriter.write(Buffer.from('uni'));
  await uniWriter.close();
  const biWriter = bi.writable.getWriter();
  await biWriter.write(Buffer.from('bi'));
  await biWriter.close();
  for await (const stream of cs.incomingUnidirectionalStreams) {
    assert.ok(stream instanceof WebTransportReceiveStream);
    assert.equal((await readAll(stream)).toString(), 'uni');
    break;
  }
  for await (const { readable, writable } of cs.incomingBidirectionalStreams) {
    assert.equal((await readAll(readable)).toString(), 'bi');
    assert.ok(writable instanceof WebTransportSendStream);
    break;
  }
});

test('incoming stream iterators end when the session closes', async (t) => {
  const { cs, ss } = await connected(t);
  const ended = (async () => {
    let count = 0;
    for await (const stream of ss.incomingUnidirectionalStreams) {
      void stream;
      ++count;
    }
    for await (const stream of ss.incomingBidirectionalStreams) void stream;
    return count;
  })();
  const writable = await cs.createUnidirectionalStream();
  await writable.getWriter().write(Buffer.from('x'));
  await sleep(100);
  cs.close();
  assert.equal(await within(ended), 1);
});

test('Duplex.fromWeb works with pipeline()', async (t) => {
  const { cs, ss } = await connected(t);
  echoStreams(ss);
  const duplex = Duplex.fromWeb(await cs.createBidirectionalStream());
  const input = Array.from({ length: 50 }, (_, index) => Buffer.alloc(10000, index));
  const output = [];
  await pipeline(
    Readable.from(input),
    duplex,
    new Writable({
      write(chunk, _encoding, callback) {
        output.push(chunk);
        callback();
      },
    }),
  );
  assert.deepEqual(Buffer.concat(output), Buffer.concat(input));
});

test('a peer reset errors the reader with the stream error code', async (t) => {
  const { cs, ss } = await connected(t);
  const writable = await cs.createUnidirectionalStream();
  const writer = writable.getWriter();
  await writer.write(Buffer.from('abc'));
  const incoming = await first(ss.incomingUnidirectionalStreams);
  const error = readError(incoming);
  await writer.abort(new WebTransportError('go away', { streamErrorCode: 7 }));
  assert.ok(isStreamError(7)(await error));
});

test('a reset without a WebTransportError uses code 0, and a bidirectional peer can reset too', async (t) => {
  const { cs, ss } = await connected(t);
  const { readable, writable } = await cs.createBidirectionalStream();
  const writer = writable.getWriter();
  await writer.write(Buffer.from('abc'));
  const incoming = await first(ss.incomingBidirectionalStreams);
  const clientSees = readError(readable);
  const serverSees = readError(incoming.readable);
  await incoming.writable.abort(new WebTransportError('', { streamErrorCode: 4294967295 }));
  await writer.abort(new Error('plain'));
  assert.ok(isStreamError(4294967295)(await clientSees));
  assert.ok(isStreamError(0)(await serverSees));
});

test('cancel sends STOP_SENDING and errors the peer writer with its code', async (t) => {
  const { cs, ss } = await connected(t);
  const { writable } = await cs.createBidirectionalStream();
  const writer = writable.getWriter();
  await writer.write(Buffer.from('abc'));
  const incoming = await first(ss.incomingBidirectionalStreams);
  const closed = writer.closed.then(
    () => assert.fail('closed without error'),
    (error) => error,
  );
  await incoming.readable.cancel(new WebTransportError('enough', { streamErrorCode: 5 }));
  assert.ok(isStreamError(5)(await closed));
  await assert.rejects(writer.write(Buffer.from('more')), isStreamError(5));
});

test('a session that ends errors streams that are still open', async (t) => {
  const { cs, ss } = await connected(t);
  const { readable, writable } = await cs.createBidirectionalStream();
  await writable.getWriter().write(Buffer.from('x'));
  await first(ss.incomingBidirectionalStreams);
  const error = readError(readable);
  ss.close();
  const caught = await within(error);
  assert.ok(caught instanceof WebTransportError);
  assert.equal(caught.source, 'session');
});

test('cancel on a datagram readable stops queueing', async (t) => {
  const { cs, ss } = await connected(t);
  await ss.datagrams.readable.cancel();
  const writer = cs.datagrams.writable.getWriter();
  for (let i = 0; i < 10; ++i) await writer.write(Buffer.alloc(8));
  await sleep(200);
  cs.close();
  await ss.closed;
});

test('closed resolves with close info for local close, peer close and both directions', async (t) => {
  for (const [closer, other] of [
    ['cs', 'ss'],
    ['ss', 'cs'],
  ]) {
    const sessions = await connected(t);
    sessions[closer].close({ closeCode: 7, reason: 'bye' });
    assert.deepEqual(await sessions[closer].closed, {
      cause: 'local',
      closeCode: 7,
      reason: 'bye',
    });
    assert.deepEqual(await sessions[other].closed, { cause: 'peer', closeCode: 7, reason: 'bye' });
  }
});

test('close() without options reports code 0 and an empty reason', async (t) => {
  const { cs, ss } = await connected(t);
  cs.close();
  assert.deepEqual(await ss.closed, { cause: 'peer', closeCode: 0, reason: '' });
});

test('closed also resolves when the client closes the connection', async (t) => {
  const { client, cs, ss } = await connected(t);
  await client.close();
  assert.equal((await cs.closed).cause, 'endpoint-stopped');
  assert.equal((await ss.closed).cause, 'connection-lost');
});

test('closed resolves, never rejects, when the connection is lost', async (t) => {
  const { server, port } = await startServer(t, { idleTimeoutMs: 500 });
  const client = makeClient(t, port, { idleTimeoutMs: 500 });
  const ssP = once(server, 'session');
  const cs = await client.connect();
  const ss = await ssP;
  const [clientInfo, serverInfo] = await Promise.all([cs.closed, ss.closed]);
  assert.equal(clientInfo.cause, 'idle-timeout');
  assert.equal(serverInfo.cause, 'idle-timeout');
  const stopped = await connected(t);
  await stopped.server.stop();
  assert.equal((await stopped.ss.closed).cause, 'endpoint-stopped');
});

test('close() validates its arguments', async (t) => {
  const { cs } = await connected(t);
  for (const closeCode of [-1, 2 ** 32, 1.5, '7'])
    assert.throws(() => cs.close({ closeCode }), RangeError);
  for (const reason of [1, null, {}]) assert.throws(() => cs.close({ reason }), TypeError);
  assert.equal(await pending(cs.closed), true);
});

test('drain() resolves the peer draining promise once, in both directions', async (t) => {
  for (const [asker, asked] of [
    ['cs', 'ss'],
    ['ss', 'cs'],
  ]) {
    const sessions = await connected(t);
    assert.equal(await pending(sessions[asked].draining), true);
    sessions[asker].drain();
    await within(sessions[asked].draining);
    assert.equal(await pending(sessions[asker].draining), true);
    sessions[asker].drain();
    assert.equal(await pending(sessions[asked].closed, 200), true);
  }
});

test('shutdown() does not block JavaScript: a client reacts to the drain and ends early', async (t) => {
  const { server, port, cs, ss } = await connected(t);
  const draining = cs.draining.then(() => cs.close({ closeCode: 3, reason: 'moving on' }));
  const start = Date.now();
  const shutdown = server.shutdown({ timeout: 10000, closeCode: 9, reason: 'deploy' });
  assert.ok(shutdown instanceof Promise);
  await draining; // JavaScript ran while shutdown() waited.
  await shutdown;
  assert.ok(Date.now() - start < 8000, 'waited for the whole timeout');
  assert.deepEqual(await cs.closed, { cause: 'local', closeCode: 3, reason: 'moving on' });
  assert.deepEqual(await ss.closed, { cause: 'peer', closeCode: 3, reason: 'moving on' });
  await assert.rejects(makeClient(t, port).connect(), WebTransportError);
});

test('shutdown() closes sessions that do not react after the timeout and refuses new ones', async (t) => {
  const { server, port, cs, ss } = await connected(t);
  const start = Date.now();
  await server.shutdown({ timeout: 300, closeCode: 9, reason: 'deploy' });
  assert.ok(Date.now() - start >= 250);
  assert.deepEqual(await cs.closed, { cause: 'peer', closeCode: 9, reason: 'deploy' });
  assert.deepEqual(await ss.closed, { cause: 'endpoint-stopped', closeCode: 9, reason: 'deploy' });
  await cs.draining;
  await assert.rejects(makeClient(t, port).connect(), WebTransportError);
  await server.stop();
});

test('server.stop() resolves and Symbol.asyncDispose stops server, client and session', async (t) => {
  const { server, client, cs, ss } = await connected(t);
  await ss[Symbol.asyncDispose]();
  assert.equal((await cs.closed).cause, 'peer');
  await client[Symbol.asyncDispose]();
  await server[Symbol.asyncDispose]();
  await server.stop();
});

test('connect rejects with WebTransportError for a path mismatch (403)', async (t) => {
  const { port } = await startServer(t);
  const client = makeClient(t, port, { url: `https://127.0.0.1:${port}/nope` });
  await assert.rejects(
    client.connect(),
    (error) =>
      error instanceof WebTransportError && error.source === 'session' && /403/.test(error.message),
  );
});

test('connect rejects for a wrong hash, and a hex string hash works', async (t) => {
  const { port } = await startServer(t);
  const bad = makeClient(t, port, {
    serverCertificateHashes: [{ algorithm: 'sha-256', value: Buffer.alloc(32) }],
  });
  await assert.rejects(bad.connect(), (error) => error instanceof WebTransportError);

  const good = makeClient(t, port, {
    serverCertificateHashes: [{ algorithm: 'sha-256', value: certHash.toString('hex') }],
  });
  assert.ok((await good.connect()) instanceof Session);
});

test('connect rejects for a self-signed certificate without hashes', async (t) => {
  const { port } = await startServer(t);
  const client = new Client({ url: `https://127.0.0.1:${port}/echo` });
  t.after(() => client.close());
  await assert.rejects(client.connect(), (error) => error.source === 'session');
});

test('close() before the session exists rejects connect()', async (t) => {
  const { port } = await startServer(t);
  const client = makeClient(t, port);
  const connecting = client.connect();
  const rejected = assert.rejects(connecting, WebTransportError);
  const start = Date.now();
  await client.close();
  await rejected;
  assert.ok(Date.now() - start < 1000, 'close() must not wait for a handshake timeout');
});

test('configuration validation rejects connect() without a WebTransportError', async () => {
  const hash = { algorithm: 'sha-256', value: certHash };
  const invalid = async (config) => {
    let client;
    try {
      client = new Client(config); // Some fields are rejected right away.
    } catch (error) {
      return assert.ok(!(error instanceof WebTransportError));
    }
    await assert.rejects(client.connect(), (error) => !(error instanceof WebTransportError));
  };
  await invalid({});
  await invalid({ url: 'http://x/' });
  await invalid({
    url: 'https://127.0.0.1:1/echo',
    serverCertificateHashes: [{ algorithm: 'sha-256', value: Buffer.alloc(31) }],
  });
  await invalid({
    url: 'https://127.0.0.1:1/echo',
    serverCertificateHashes: [{ algorithm: 'sha-256', value: 'abcd' }],
  });
  await invalid({
    url: 'https://127.0.0.1:1/echo',
    serverCertificateHashes: [{ algorithm: 'md5', value: certHash }],
  });
  const client = new Client({ url: 'https://127.0.0.1:1/echo', serverCertificateHashes: [hash] });
  await client.close();
});

test('connect twice rejects; reconnect works after failure and after close', async (t) => {
  const { port } = await startServer(t);
  const client = makeClient(t, port);
  const firstConnect = client.connect();
  await assert.rejects(client.connect());
  const cs = await firstConnect;
  await assert.rejects(client.connect()); // open

  await client.close();
  assert.equal((await cs.closed).cause, 'endpoint-stopped');

  const second = await client.connect();
  assert.ok(second instanceof Session);
  await client.close();
  await second.closed;

  // Failure then reconnect.
  const failing = makeClient(t, port, { url: `https://127.0.0.1:${port}/nope` });
  await assert.rejects(failing.connect(), WebTransportError);
  await assert.rejects(failing.connect(), WebTransportError);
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
    client.connect().then((session) => session.closed);
  `;
  const child = spawn(process.execPath, ['-e', script], { stdio: 'inherit', timeout: 10000 });
  const [code, signal] = await once(child, 'exit', 11000);
  assert.deepEqual([code, signal], [0, null]);
});

test('a process whose connect fails exits on its own', async (t) => {
  const { port } = await startServer(t);
  const script = `
    const { Client } = require(${JSON.stringify(path.join(__dirname, 'index.js'))});
    new Client({ url: 'https://127.0.0.1:${port}/nope' }).connect().catch(() => {});
  `;
  const child = spawn(process.execPath, ['-e', script], { stdio: 'inherit', timeout: 10000 });
  const [code, signal] = await once(child, 'exit', 11000);
  assert.deepEqual([code, signal], [0, null]);
});

test('a datagram flood does not starve setImmediate', async (t) => {
  const { cs, ss } = await connected(
    t,
    { maxPendingDatagrams: 65536 },
    { maxPendingDatagrams: 65536 },
  );
  let received = 0;
  let atImmediate = -1;
  (async () => {
    for await (const datagram of ss.datagrams.readable) {
      void datagram;
      if (++received === 1) setImmediate(() => (atImmediate = received));
    }
  })();
  const writer = cs.datagrams.writable.getWriter();
  const payload = Buffer.alloc(16);
  // Respect backpressure: a full native send queue drops datagrams (counted as
  // send_rejected_queue_full), so send in batches and yield until 20000 were accepted.
  const accepted = () => Number(cs.statistics().datagrams_sent);
  for (let attempts = 0; accepted() < 20000 && attempts < 2000; ++attempts) {
    for (let i = 0; i < 100; ++i) writer.write(payload);
    await new Promise((resolve) => setImmediate(resolve));
  }
  assert.ok(accepted() >= 20000, `only ${accepted()} datagrams were accepted`);
  await sleep(300);
  for (let last = -1; last !== received; await sleep(300)) last = received;
  assert.ok(received > 2048, `only ${received} datagrams arrived`);
  assert.ok(
    atImmediate > 0 && atImmediate < received,
    `setImmediate ran after ${atImmediate} of ${received}`,
  );
});
