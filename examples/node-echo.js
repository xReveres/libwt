'use strict';
const { Server } = require('../bindings/node');
if (process.argv.length !== 5) {
  console.error('Usage: node node-echo.js PORT CERT KEY');
  process.exit(2);
}
const [port, certificateFile, privateKeyFile] = process.argv.slice(2);
const server = new Server({ port: Number(port), certificateFile, privateKeyFile, path: '/echo' });
server.on('session', (session) => {
  const sample = session.transportStatistics();
  console.log(`SAMPLE available=${sample.available} session=${session.id}`);
  session.datagrams.readable.pipeTo(session.datagrams.writable).catch(() => {});
  // Streams are byte streams: echo bytes as they arrive and mirror FIN and resets (pipeTo
  // aborts the output with the input's error). A client unidirectional stream is echoed on a
  // new server-opened unidirectional stream.
  (async () => {
    for await (const { readable, writable } of session.incomingBidirectionalStreams) {
      console.log(`STREAM ${readable.id} bidi`);
      readable.pipeTo(writable).catch(() => {});
    }
  })().catch(() => {});
  (async () => {
    for await (const readable of session.incomingUnidirectionalStreams) {
      console.log(`STREAM ${readable.id} uni`);
      session
        .createUnidirectionalStream()
        .then((writable) => readable.pipeTo(writable))
        .catch(() => {});
    }
  })().catch(() => {});
  session.closed.then(() => console.log('CLOSED'));
});
server.start().then(
  () => console.log('READY'),
  (error) => {
    console.error(error);
    process.exit(1);
  },
);
process.on('SIGHUP', () => {
  try {
    server.reloadCertificate(certificateFile, privateKeyFile);
    console.log('RELOADED');
  } catch (error) {
    console.log(`RELOAD_FAILED: ${error.message}`);
  }
});
const stop = async () => {
  await server.stop();
  const stats = server.statistics();
  console.log(
    `STATS received=${stats.datagrams_received} sent=${stats.datagrams_sent} active=${stats.active_sessions} streams=${stats.streams_accepted} stream_bytes=${stats.stream_bytes_received} active_streams=${stats.active_streams}`,
  );
  process.exit(
    stats.datagrams_received > 0n &&
      stats.datagrams_sent > 0n &&
      stats.sessions_rejected > 0n &&
      stats.active_sessions === 0n &&
      stats.active_streams === 0n &&
      stats.sessions_accepted === stats.sessions_closed &&
      stats.connections_accepted === stats.connections_closed
      ? 0
      : 4,
  );
};
process.on('SIGTERM', stop);
process.on('SIGINT', stop);
