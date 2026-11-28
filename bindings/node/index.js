'use strict';
const { EventEmitter } = require('node:events');
const path = require('node:path');
const native = require(
  process.env.LIBWT_NODE_ADDON || path.join(__dirname, '../../build/bindings/node/wt_node.node'),
);

const sessionKey = Symbol('libwt session');
const streamKey = Symbol('libwt stream');

function errorCode(code, name = 'code') {
  if (!Number.isInteger(code) || code < 0 || code > 0xffffffff)
    throw new RangeError(`${name} must be an unsigned 32-bit integer`);
  return code;
}

class Stream extends EventEmitter {
  #handle;
  #id;
  constructor(key, handle, info) {
    super();
    if (key !== streamKey) throw new TypeError('Stream instances are created by libwt');
    this.#handle = handle;
    this.#id = info.id;
    Object.defineProperty(this, 'sessionId', { value: info.sessionId, enumerable: true });
    Object.defineProperty(this, 'bidirectional', { value: info.bidirectional, enumerable: true });
    Object.defineProperty(this, 'local', { value: info.local, enumerable: true });
  }
  // QUIC stream id (bigint); null until MsQuic assigns one to a server-opened stream.
  get id() {
    if (this.#id === null) this.#id = native.streamId(this.#handle);
    return this.#id;
  }
  send(data, { fin = false } = {}) {
    return native.streamSend(this.#handle, data, Boolean(fin));
  }
  finish() {
    return native.streamAction(this.#handle, 0, 0);
  }
  reset(code = 0) {
    native.streamAction(this.#handle, 1, errorCode(code));
  }
  stopSending(code = 0) {
    native.streamAction(this.#handle, 2, errorCode(code));
  }
  getStatistics() {
    return native.streamStatistics(this.#handle);
  }
}

class Session extends EventEmitter {
  #handle;
  #open;
  #draining = false;
  constructor(key, id, handle, request, protocolVersion, open) {
    super();
    if (key !== sessionKey) throw new TypeError('Session instances are created by libwt');
    Object.defineProperty(this, 'id', { value: id, enumerable: true });
    Object.defineProperty(this, 'request', { value: Object.freeze(request), enumerable: true });
    Object.defineProperty(this, 'protocolVersion', { value: protocolVersion, enumerable: true });
    Object.defineProperty(this, 'datagrams', {
      value: Object.freeze({
        get maxDatagramSize() {
          return native.maxDatagramSize(handle);
        },
      }),
      enumerable: true,
    });
    this.#handle = handle;
    this.#open = open;
    this.once('draining', () => (this.#draining = true));
  }
  // True once the peer asked to end the session (DRAIN or GOAWAY); 'draining' announces it.
  get draining() {
    return this.#draining;
  }
  drain() {
    native.drain(this.#handle);
  }
  get closed() {
    return native.sessionClosed(this.#handle);
  }
  send(data) {
    return native.send(this.#handle, data);
  }
  close({ closeCode = 0, reason = '' } = {}) {
    if (typeof reason !== 'string') throw new TypeError('reason must be a string');
    native.close(this.#handle, errorCode(closeCode, 'closeCode'), reason);
  }
  openBidirectionalStream() {
    return this.#open(this.#handle, true);
  }
  openUnidirectionalStream() {
    return this.#open(this.#handle, false);
  }
  statistics() {
    return native.sessionStatistics(this.#handle);
  }
  transportStatistics() {
    return native.transportStatistics(this.#handle);
  }
}

const streamEvents = {
  'stream-data': 'data',
  drain: 'drain',
  finish: 'finish',
  reset: 'reset',
  'stop-sending': 'stopSending',
  'stream-close': 'close',
};

// Event dispatch shared by Server and Client: native callbacks queue events that poll()
// turns into Session, Stream and endpoint events.
class Endpoint extends EventEmitter {
  #sessions = new Map();
  #streams = new Map();
  #events = [];
  #eventIndex = 0;
  #dispatching = false;
  #pollAgain = false;
  constructor(handle) {
    super();
    this.handle = handle;
  }
  #openStream = (sessionHandle, bidirectional) => {
    const opened = native.openStream(sessionHandle, bidirectional, this.handle);
    if (opened === null) return null;
    const stream = new Stream(streamKey, opened.handle, opened.info);
    this.#streams.set(opened.id, stream);
    return stream;
  };
  // Dispatches up to `limit` events; the rest follows via setImmediate so I/O is not starved.
  poll(limit = 1024) {
    if (this.#dispatching) {
      this.#pollAgain = true;
      return;
    }
    this.#dispatching = true;
    try {
      do {
        this.#pollAgain = false;
        for (const event of native.poll(this.handle)) this.#events.push(event);
        while (this.#eventIndex < this.#events.length && limit-- > 0) {
          const event = this.#events[this.#eventIndex++];
          if (event.type === 'session') {
            const session = new Session(
              sessionKey,
              event.id,
              event.handle,
              event.request,
              event.protocolVersion,
              this.#openStream,
            );
            this.#sessions.set(event.id, session);
            this.emit('session', session);
          } else if (event.type === 'log') {
            const { level, message, sessionId } = event;
            this.emit(
              'log',
              sessionId === undefined ? { level, message } : { level, message, sessionId },
            );
          } else if (event.type === 'stream') {
            const stream = new Stream(streamKey, event.handle, event.info);
            const session = this.#sessions.get(event.info.sessionId);
            if (!session) continue;
            this.#streams.set(event.id, stream);
            session.emit('stream', stream);
          } else if (event.type in streamEvents) {
            const stream = this.#streams.get(event.id);
            if (!stream) continue;
            if (event.type === 'stream-close') this.#streams.delete(event.id);
            const name = streamEvents[event.type];
            if (name === 'data') stream.emit(name, event.data);
            else if (name === 'reset' || name === 'stopSending') stream.emit(name, event.code);
            else stream.emit(name);
          } else if (event.type === 'server-close') {
            this.emit('close', event.session);
            this.ended();
          } else if (event.type === 'failure') {
            this.emit('failure', event.message);
            this.ended();
          } else {
            const session = this.#sessions.get(event.id);
            if (!session) continue;
            if (event.type === 'datagram') session.emit('datagram', event.data);
            else if (event.type === 'draining') session.emit('draining');
            else if (event.type === 'close') {
              this.#sessions.delete(event.id);
              this.#events.splice(this.#eventIndex, 0, { type: 'server-close', session });
              session.emit('close', event.info);
            }
          }
        }
        if (this.#eventIndex < this.#events.length) {
          setImmediate(() => this.poll());
          break;
        }
        this.#events = [];
        this.#eventIndex = 0;
      } while (this.#pollAgain);
    } finally {
      if (this.#eventIndex) {
        this.#events = this.#events.slice(this.#eventIndex);
        this.#eventIndex = 0;
      }
      this.#dispatching = false;
    }
  }
  // Called after a session's 'close' or a 'failure'; the client stops holding the event loop.
  ended() {}
  statistics() {
    return native.statistics(this.handle);
  }
}

class Server extends Endpoint {
  #started = false;
  #ref = true;
  constructor(config) {
    super(native.create(config));
  }
  start() {
    if (this.#started) return;
    native.start(this.handle, () => this.poll(), this.#ref);
    this.#started = true;
  }
  stop() {
    this.#started = false;
    native.stop(this.handle);
    this.poll(Infinity);
  }
  // Blocks like stop(): GOAWAY and DRAIN, up to `timeout` ms for sessions to end, then
  // close(closeCode, reason) for the rest.
  shutdown({ timeout = 0, closeCode = 0, reason = '' } = {}) {
    if (typeof reason !== 'string') throw new TypeError('reason must be a string');
    this.#started = false;
    native.shutdown(
      this.handle,
      errorCode(timeout, 'timeout'),
      errorCode(closeCode, 'closeCode'),
      reason,
    );
    this.poll(Infinity);
  }
  // Like net.Server: a started server keeps the process alive unless unref()ed.
  ref() {
    native.ref(this.handle, (this.#ref = true));
    return this;
  }
  unref() {
    native.ref(this.handle, (this.#ref = false));
    return this;
  }
  reloadCertificate(cert, key) {
    native.reload(this.handle, cert, key);
  }
}

// One WebTransport session over one QUIC connection; holds the event loop only while
// connecting or open.
class Client extends Endpoint {
  constructor(config) {
    super(native.createClient(config));
  }
  connect() {
    native.connect(this.handle, () => this.poll());
  }
  ended() {
    native.ref(this.handle, false);
  }
  close() {
    native.stop(this.handle);
    this.poll(Infinity);
  }
}
module.exports = { Server, Client, Session, Stream };
