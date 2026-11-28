'use strict';
const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { test } = require('node:test');
const {
  Server,
  Session,
  WebTransportError,
  WebTransportReceiveStream,
  WebTransportSendStream,
} = require('./index');

test('configuration and lifecycle', async () => {
  assert.throws(() => new Server({ port: 65536 }), /port exceeds 65535/);
  assert.throws(() => new Server({ maxConnections: 0 }), /maxConnections/);
  assert.throws(() => new Server({ maxPendingDatagrams: 0 }), /maxPendingDatagrams/);
  const server = new Server({});
  const logs = [];
  server.on('log', (record) => logs.push(record));
  assert.equal(server.statistics().connections_accepted, 0n);
  assert.equal(server.statistics().bridge_dropped_datagrams, 0n);
  assert.equal(server.statistics().bridge_dropped_logs, 0n);
  await assert.rejects(server.start(), /Certificate, private key/);
  server.poll(); // Failed start left nothing running.
  assert.deepEqual(
    logs.map(({ level }) => level),
    ['error'],
  );
  assert.match(logs[0].message, /Certificate, private key/);
  assert.equal(logs[0].sessionId, undefined);
  assert.throws(() => server.reloadCertificate('missing', 'missing'), /not running/);
  server.poll();
  assert.equal(logs.length, 2);
  assert.equal(server.statistics().certificate_reload_errors, 1n);
  await server.stop();
  await server.stop();
});

test('logs have a separate bounded queue after failed startup', async () => {
  const server = new Server({ maxConnections: 1 });
  let delivered = 0;
  server.on('log', () => ++delivered);
  await assert.rejects(server.start(), /Certificate, private key/);
  for (let index = 0; index < 300; ++index)
    assert.throws(() => server.reloadCertificate('missing', 'missing'), /not running/);
  assert.equal(server.statistics().bridge_dropped_logs, 45n);
  server.poll();
  assert.equal(delivered, 256);
  assert.equal(server.statistics().bridge_dropped_logs, 45n);
  assert.throws(() => server.reloadCertificate('missing', 'missing'), /not running/);
  server.poll();
  assert.equal(delivered, 257);
  await server.stop();
});

test('a throwing log listener leaves later records for poll', async () => {
  const server = new Server({});
  const delivered = [];
  server.on('log', (record) => {
    delivered.push(record.message);
    if (delivered.length === 1) throw new Error('listener test');
  });
  await assert.rejects(server.start(), /Certificate, private key/);
  assert.throws(() => server.reloadCertificate('missing', 'missing'), /not running/);
  assert.throws(() => server.poll(), /listener test/);
  assert.equal(delivered.length, 1);
  server.poll();
  assert.equal(delivered.length, 2);
  await server.stop();
});

test('numeric configuration validates boundaries and reads each getter once', () => {
  for (const name of [
    'port',
    'idleTimeoutMs',
    'handshakeTimeoutMs',
    'maxConnections',
    'maxPendingDatagrams',
    'maxIncomingBidirectionalStreams',
    'maxIncomingUnidirectionalStreams',
    'streamSendQueueBytes',
  ]) {
    for (const value of [NaN, Infinity, -Infinity, -1, 1.5, 4294967296]) {
      assert.throws(() => new Server({ [name]: value }), name);
    }
  }
  for (const [name, values] of Object.entries({
    port: [0, 65535],
    idleTimeoutMs: [0, 4294967295],
    handshakeTimeoutMs: [0, 4294967295],
    maxConnections: [1, 65536],
    maxPendingDatagrams: [1, 65536],
    maxIncomingBidirectionalStreams: [0, 65535],
    maxIncomingUnidirectionalStreams: [0, 65535],
    streamSendQueueBytes: [1, 4294967295],
  })) {
    for (const value of values) new Server({ [name]: value }).stop();
  }
  const values = {
    bindAddress: '127.0.0.1',
    port: 0,
    certificateFile: '',
    privateKeyFile: '',
    idleTimeoutMs: 0,
    handshakeTimeoutMs: 0,
    maxConnections: 1,
    maxPendingDatagrams: 1,
    maxIncomingBidirectionalStreams: 1,
    maxIncomingUnidirectionalStreams: 1,
    streamSendQueueBytes: 1,
    path: '/echo',
    origin: '',
    authority: '',
  };
  const config = {};
  const reads = new Map();
  for (const [name, value] of Object.entries(values)) {
    Object.defineProperty(config, name, {
      get() {
        reads.set(name, (reads.get(name) || 0) + 1);
        return value;
      },
    });
  }
  new Server(config).stop();
  for (const name of Object.keys(values)) assert.equal(reads.get(name), 1, name);
  assert.throws(() => new Server({ logLevel: 'trace' }), /logLevel/);
  for (const level of ['error', 'warning', 'info', 'debug']) new Server({ logLevel: level }).stop();
  assert.throws(() => new Server({ maxConnections: 65537 }), /maxConnections/);
  assert.throws(() => new Server({ maxPendingDatagrams: 65537 }), /maxPendingDatagrams/);
});

async function withCertificate(run) {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'libwt-node-'));
  try {
    const cert = path.join(directory, 'cert.pem');
    const key = path.join(directory, 'key.pem');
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
        key,
        '-out',
        cert,
      ],
      { stdio: 'ignore' },
    );
    await run({ bindAddress: '127.0.0.1', certificateFile: cert, privateKeyFile: key });
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
}

test('a started server owns no timer and failed startup leaves nothing running', async () => {
  const failed = new Server({});
  await assert.rejects(failed.start(), /Certificate, private key/);
  await failed.stop();
  await withCertificate(async (config) => {
    const server = new Server(config);
    await server.start();
    await server.start();
    const timeouts = () =>
      process.getActiveResourcesInfo().filter((name) => name === 'Timeout').length;
    assert.equal(timeouts(), 0);
    server.poll();
    await server.stop();
    await server.stop();
    await server.start();
    assert.equal(timeouts(), 0);
    await server.stop();
  });
});

test('unref lets the process exit while a server is started; ref and unref chain', async () => {
  await withCertificate((config) => {
    const script = `
      const { Server } = require(${JSON.stringify(path.join(__dirname, 'index.js'))});
      const server = new Server(${JSON.stringify({ ...config, port: 0 })});
      assert = require('node:assert');
      assert.equal(server.unref(), server);
      server.start();
      assert.equal(server.ref().unref(), server);
    `;
    execFileSync(process.execPath, ['-e', script], { timeout: 10000 });
  });
});

test('native start, repeated start, stop, and restart', async () => {
  await withCertificate(async (config) => {
    const server = new Server(config);
    await server.start();
    await server.start();
    await server.stop();
    await server.stop();
    await server.start();
    await server.stop();
  });
});

test('every Promise method rejects instead of throwing', async () => {
  const server = new Server({});
  for (const options of [{ timeout: -1 }, { closeCode: 2 ** 32 }, { reason: 1 }]) {
    let promise;
    assert.doesNotThrow(() => (promise = server.shutdown(options)));
    await assert.rejects(promise, options.reason ? TypeError : RangeError);
  }
  await server.stop();
});

test('server.shutdown() on a started server resolves and leaves it stopped', async () => {
  await withCertificate(async (config) => {
    const server = new Server(config);
    await server.start();
    const first = server.shutdown();
    assert.equal(server.shutdown(), first);
    await first;
    await server.start(); // Restartable, like after stop().
    await server[Symbol.asyncDispose]();
  });
});

test('WebTransportError mirrors the browser class', () => {
  const error = new WebTransportError('boom', { streamErrorCode: 7 });
  assert.ok(error instanceof DOMException);
  assert.ok(error instanceof Error);
  assert.equal(error.name, 'WebTransportError');
  assert.equal(error.message, 'boom');
  assert.equal(error.source, 'stream');
  assert.equal(error.streamErrorCode, 7);
  assert.equal(new WebTransportError().streamErrorCode, null);
  assert.equal(new WebTransportError('', { source: 'session' }).source, 'session');
  assert.throws(() => new WebTransportError('', { streamErrorCode: -1 }), RangeError);
  assert.throws(() => new WebTransportError('', { streamErrorCode: 2 ** 32 }), RangeError);
});

test('stream configuration bounds and API shape', async () => {
  assert.throws(() => new Server({ maxIncomingBidirectionalStreams: 65536 }), /65535/);
  assert.throws(() => new Server({ maxIncomingUnidirectionalStreams: 65536 }), /65535/);
  assert.throws(() => new Server({ streamSendQueueBytes: 0 }), /streamSendQueueBytes/);
  assert.throws(() => new Session(), /created by libwt/);
  assert.throws(() => new WebTransportReceiveStream(), /created by libwt/);
  assert.throws(() => new WebTransportSendStream(), /created by libwt/);
  assert.ok(WebTransportReceiveStream.prototype instanceof ReadableStream);
  assert.ok(WebTransportSendStream.prototype instanceof WritableStream);
  for (const name of [
    'createBidirectionalStream',
    'createUnidirectionalStream',
    'close',
    'drain',
    'statistics',
    'transportStatistics',
  ])
    assert.equal(typeof Session.prototype[name], 'function', name);
  for (const name of ['getStats'])
    for (const type of [WebTransportReceiveStream, WebTransportSendStream])
      assert.equal(typeof type.prototype[name], 'function', name);
  assert.equal(Session.prototype.send, undefined);
  const server = new Server({});
  const stats = server.statistics();
  for (const name of [
    'streams_opened',
    'streams_accepted',
    'streams_rejected',
    'streams_closed',
    'active_streams',
    'stream_bytes_received',
    'stream_chunks_received',
    'stream_bytes_sent',
    'stream_sends',
    'stream_send_rejected_too_large',
    'stream_send_rejected_queue_full',
    'stream_send_rejected_closed',
    'stream_send_errors',
    'stream_queued_bytes',
  ])
    assert.equal(stats[name], 0n, name);
  assert.equal(server.send, undefined);
  assert.equal(server.close, undefined);
  assert.equal(server.sessionStatistics, undefined);
  assert.equal(server.transportStatistics, undefined);
  await server.stop();
});
