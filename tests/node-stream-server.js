'use strict';
const { createHash } = require('node:crypto');
const { Server } = require('../bindings/node');

const [port, certificateFile, privateKeyFile] = process.argv.slice(2);
const server = new Server({
  port: Number(port),
  certificateFile,
  privateKeyFile,
  path: '/echo',
});
const report = (...parts) => console.log(parts.join(' '));
server.on('log', (record) => console.log(`LOG ${record.level} ${record.message}`));
server.on('session', (session) => {
  session.on('close', () => report('SESSION_CLOSED'));
  session.on('stream', (stream) => {
    report('STREAM', stream.bidirectional ? 'bidi' : 'uni', stream.id, stream.local);
    stream.on('close', () => report('STREAM_CLOSED', stream.id));
    stream.on('reset', (code) => report('RESET', stream.id, code));
    stream.on('stopSending', (code) => report('STOP_SENDING', stream.id, code));
    stream.on('finish', () => report('FINISH', stream.id));
    // Client sends this to ask for server-initiated behaviour; every other
    // stream is echoed (bidi: same stream, uni: new server-opened uni stream).
    const chunks = [];
    stream.on('data', (data) => chunks.push(data));
    stream.on('finish', () => {
      const payload = Buffer.concat(chunks);
      const text = payload.toString();
      if (stream.bidirectional && text === 'open-uni') {
        const out = session.openUnidirectionalStream();
        report('OPENED_ID', out.id, out.local, out.bidirectional);
        out.send(Buffer.from('server-uni'), { fin: true });
        stream.finish();
      } else if (stream.bidirectional && text === 'open-bidi') {
        const out = session.openBidirectionalStream();
        out.on('data', (data) => out.send(data));
        out.on('finish', () => out.finish());
        out.send(Buffer.from('server-bidi'));
        stream.finish();
      } else if (stream.bidirectional && text === 'reset-me') {
        stream.reset(7);
      } else if (stream.bidirectional && text.startsWith('count:')) {
        // Large uploads: reliable delivery means no byte is lost to bridge backpressure.
        const digest = createHash('sha256').update(payload).digest('hex');
        stream.send(Buffer.from(`${payload.length}:${digest}`), { fin: true });
      } else if (stream.bidirectional && text === 'stats') {
        const stats = stream.getStatistics();
        stream.send(Buffer.from(`${stats.bytes_received}`), { fin: true });
      } else if (stream.bidirectional) {
        stream.send(payload, { fin: true });
      } else {
        const out = session.openUnidirectionalStream();
        out.send(payload, { fin: true });
      }
    });
  });
});
server.start();
console.log('READY');
process.on('SIGTERM', () => {
  server.stop();
  const stats = server.statistics();
  report('STATS', stats.streams_accepted, stats.streams_opened, stats.active_streams);
  process.exit(stats.active_streams === 0n ? 0 : 4);
});
