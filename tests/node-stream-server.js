'use strict';
const { createHash } = require('node:crypto');
const { Server, WebTransportError } = require('../bindings/node');

const [port, certificateFile, privateKeyFile] = process.argv.slice(2);
const server = new Server({
  port: Number(port),
  certificateFile,
  privateKeyFile,
  path: '/echo',
});
const report = (...parts) => console.log(parts.join(' '));
server.on('log', (record) => console.log(`LOG ${record.level} ${record.message}`));

async function sendAndClose(writable, data) {
  const writer = writable.getWriter();
  await writer.write(data);
  await writer.close();
}

async function handle(session, readable, writable) {
  const id = readable.id;
  report('STREAM', writable ? 'bidi' : 'uni', id, false);
  const chunks = [];
  try {
    for await (const data of readable) chunks.push(data);
  } catch (error) {
    if (error instanceof WebTransportError && error.source === 'stream')
      report('RESET', id, error.streamErrorCode ?? undefined);
    report('STREAM_CLOSED', id);
    return;
  }
  report('FINISH', id);
  report('STREAM_CLOSED', id);
  // Client sends this to ask for server-initiated behaviour; every other
  // stream is echoed (bidi: same stream, uni: new server-opened uni stream).
  const payload = Buffer.concat(chunks);
  const text = payload.toString();
  if (writable && text === 'open-uni') {
    const out = await session.createUnidirectionalStream();
    report('OPENED_ID', out.id, true, false);
    await sendAndClose(out, Buffer.from('server-uni'));
    await writable.close();
  } else if (writable && text === 'open-bidi') {
    const out = await session.createBidirectionalStream();
    const writer = out.writable.getWriter();
    await writer.write(Buffer.from('server-bidi'));
    await writable.close();
    for await (const data of out.readable) await writer.write(data);
    await writer.close();
  } else if (writable && text === 'reset-me') {
    await writable.abort(new WebTransportError('reset', { streamErrorCode: 7 }));
  } else if (writable && text.startsWith('count:')) {
    // Large uploads: reliable delivery means no byte is lost to bridge backpressure.
    const digest = createHash('sha256').update(payload).digest('hex');
    await sendAndClose(writable, Buffer.from(`${payload.length}:${digest}`));
  } else if (writable && text === 'stats') {
    const stats = await readable.getStats();
    await sendAndClose(writable, Buffer.from(`${stats.bytes_received}`));
  } else if (writable) {
    await sendAndClose(writable, payload);
  } else {
    await sendAndClose(await session.createUnidirectionalStream(), payload);
  }
}

async function accept(session, streams, bidirectional) {
  for await (const stream of streams)
    handle(
      session,
      bidirectional ? stream.readable : stream,
      bidirectional ? stream.writable : null,
    ).catch((error) => console.log(`HANDLER_ERROR ${error.stack}`));
}

server.on('session', (session) => {
  session.closed.then(() => report('SESSION_CLOSED'));
  accept(session, session.incomingBidirectionalStreams, true);
  accept(session, session.incomingUnidirectionalStreams, false);
});
server.start().then(() => report('READY'));
process.on('SIGTERM', async () => {
  await server.stop();
  const stats = server.statistics();
  report('STATS', stats.streams_accepted, stats.streams_opened, stats.active_streams);
  process.exit(stats.active_streams === 0n ? 0 : 4);
});
