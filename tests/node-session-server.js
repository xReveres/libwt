'use strict';
const assert = require('node:assert/strict');
const { Server, Session } = require('../bindings/node');

const [port, certificateFile, privateKeyFile] = process.argv.slice(2);
const server = new Server({
  port: Number(port),
  certificateFile,
  privateKeyFile,
  origin: 'https://localhost',
  authority: 'localhost',
});
const seen = [];
let retained;
let datagrams = 0;
server.on('session', (session) => {
  assert(session instanceof Session);
  assert.equal(typeof session.id, 'bigint');
  assert.throws(() => (session.id = 9n), TypeError);
  assert.equal(session.request.path, '/echo');
  assert.equal(session.request.authority, 'localhost');
  assert.equal(session.request.origin, 'https://localhost');
  assert.equal(typeof session.request.peerPort, 'number');
  assert.throws(() => (session.request.path = '/changed'), TypeError);
  assert.throws(() => (session.request = {}), TypeError);
  assert.equal(retained, undefined);
  retained = session;
  seen.push('session');
  server.poll(); // Reentrant poll must leave the current batch in order.
  (async () => {
    for await (const data of session.datagrams.readable) {
      assert.equal(session, retained);
      seen.push(data.toString());
      ++datagrams;
    }
  })();
  session.closed.then((info) => {
    assert.equal(info.cause, 'peer');
    seen.push('close');
    server.stop(); // Reentrant stop must preserve the remaining batch.
  });
});
const keepAlive = setInterval(() => {}, 1000);
server.start().then(() => console.log('READY'));
process.on('SIGUSR1', async () => {
  try {
    await server.stop();
    await new Promise((resolve) => setImmediate(resolve));
    assert.deepEqual(seen, ['session', 'one', 'two', 'close']);
    assert.equal(datagrams, 2);
    retained.close();
    retained.close();
    assert.equal(retained.transportStatistics().available, false);
    assert.equal(retained.datagrams.maxDatagramSize, 0);
    const stats = retained.statistics();
    assert.equal(stats.datagrams_received, 2n);
    assert.equal(stats.bytes_received, 6n);
    assert.equal(stats.bridge_dropped_datagrams, 0n);
    const weak = new WeakRef(retained);
    retained = null;
    for (let attempt = 0; attempt < 100 && weak.deref(); ++attempt) {
      await new Promise((resolve) => setImmediate(resolve));
      global.gc();
    }
    assert.equal(weak.deref(), undefined);
    clearInterval(keepAlive);
    console.log('PASS delayed polling, event order, retention, reentrancy');
    process.exit(0);
  } catch (error) {
    console.error(error);
    process.exit(4);
  }
});
