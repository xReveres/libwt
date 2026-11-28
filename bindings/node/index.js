'use strict';
const { EventEmitter } = require('node:events');
const path = require('node:path');

// Addon lookup: LIBWT_NODE_ADDON, then the libwt-<platform> package, then the build tree.
const platforms = ['linux-x64-gnu', 'linux-arm64-gnu'];
function loadAddon() {
  if (process.env.LIBWT_NODE_ADDON) return require(process.env.LIBWT_NODE_ADDON);
  const glibc = process.report?.getReport().header.glibcVersionRuntime;
  const platform = `${process.platform}-${process.arch}${glibc ? '-gnu' : ''}`;
  let failure;
  if (platforms.includes(platform)) {
    try {
      return require(`libwt-${platform}`);
    } catch (error) {
      failure = error;
    }
  }
  try {
    return require(path.join(__dirname, '../../build/bindings/node/wt_node.node'));
  } catch (error) {
    throw new Error(
      `libwt: no native addon for ${platform}. Supported platforms: ${platforms.join(', ')}. ` +
        'Build from source and set LIBWT_NODE_ADDON (see docs/node.md).',
      { cause: failure ?? error },
    );
  }
}
const native = loadAddon();

const sessionKey = Symbol('libwt session');
const streamKey = Symbol('libwt stream');
const dispatch = Symbol('libwt dispatch');

const StreamHighWaterMark = 256 * 1024; // Bytes a ReceiveStream queues before native receive pauses.
const DatagramQueue = 1024; // Datagrams a session queues for datagrams.readable; more are dropped.

function errorCode(code, name = 'code') {
  if (!Number.isInteger(code) || code < 0 || code > 0xffffffff)
    throw new RangeError(`${name} must be an unsigned 32-bit integer`);
  return code;
}

function toBuffer(chunk) {
  if (Buffer.isBuffer(chunk)) return chunk;
  if (ArrayBuffer.isView(chunk))
    return Buffer.from(chunk.buffer, chunk.byteOffset, chunk.byteLength);
  if (chunk instanceof ArrayBuffer) return Buffer.from(chunk);
  throw new TypeError('chunk must be a BufferSource');
}

// As in browsers: a DOMException with the stream error code (null when there is none) and
// whether the error concerns one stream or the whole session.
class WebTransportError extends DOMException {
  #source;
  #streamErrorCode;
  constructor(message = '', { source = 'stream', streamErrorCode = null } = {}) {
    super(message, 'WebTransportError');
    if (streamErrorCode !== null) errorCode(streamErrorCode, 'streamErrorCode');
    this.#source = source;
    this.#streamErrorCode = streamErrorCode;
  }
  get source() {
    return this.#source;
  }
  get streamErrorCode() {
    return this.#streamErrorCode;
  }
}

const abortCode = (reason) =>
  reason instanceof WebTransportError ? (reason.streamErrorCode ?? 0) : 0;
const sessionEnded = () => new WebTransportError('The session ended', { source: 'session' });

function deferred() {
  const result = {};
  result.promise = new Promise((resolve, reject) => Object.assign(result, { resolve, reject }));
  return result;
}

// Native stream plus the controllers of its two WHATWG streams; fed by Endpoint.poll().
class StreamCore {
  recv = null;
  send = null;
  recvOpen = false;
  sendOpen = false;
  held = false; // Native receive is paused because the ReceiveStream's queue is full.
  sendOrder = null;
  waiter = null; // Resolves when the native send queue drains.
  constructor(endpoint, handle, info, limits) {
    this.endpoint = endpoint;
    this.limits = limits;
    this.handle = handle;
    this.info = info;
    this.readable =
      info.bidirectional || !info.local ? new WebTransportReceiveStream(streamKey, this) : null;
    this.writable =
      info.bidirectional || info.local ? new WebTransportSendStream(streamKey, this) : null;
  }
  wake() {
    const waiter = this.waiter;
    this.waiter = null;
    if (waiter) waiter();
  }
  resume() {
    if (!this.held) return;
    this.held = false;
    native.streamPause(this.handle, false, this.endpoint);
  }
  failReceive(error) {
    if (!this.recvOpen) return;
    this.recvOpen = false;
    this.recv.error(error);
  }
  failSend(error) {
    if (this.sendOpen) {
      this.sendOpen = false;
      this.send.error(error);
    }
    this.wake();
  }
  [dispatch](event) {
    switch (event.type) {
      case 'stream-data':
        if (!this.recvOpen) return;
        this.recv.enqueue(event.data);
        if (this.recv.desiredSize <= 0 && !this.held) {
          this.held = true;
          native.streamPause(this.handle, true, this.endpoint);
        }
        break;
      case 'finish':
        if (this.recvOpen) {
          this.recvOpen = false;
          this.recv.close();
        }
        break;
      case 'reset':
        this.failReceive(
          new WebTransportError('The peer reset the stream', {
            streamErrorCode: event.code ?? null,
          }),
        );
        break;
      case 'stop-sending':
        this.failSend(
          new WebTransportError('The peer asked to stop sending', {
            streamErrorCode: event.code ?? null,
          }),
        );
        break;
      case 'drain':
        this.wake();
        break;
      case 'stream-close':
        this.failReceive(sessionEnded());
        this.failSend(sessionEnded());
        break;
    }
  }
}

// Incoming data of one stream. Reading less than it receives pauses native receive.
class WebTransportReceiveStream extends ReadableStream {
  #core;
  constructor(key, core) {
    if (key !== streamKey) throw new TypeError('Streams are created by libwt');
    super(
      {
        start(controller) {
          core.recv = controller;
          core.recvOpen = true;
        },
        pull: () => core.resume(),
        cancel(reason) {
          core.recvOpen = false;
          native.streamAction(core.handle, 2, abortCode(reason));
        },
      },
      new ByteLengthQueuingStrategy({ highWaterMark: StreamHighWaterMark }),
    );
    this.#core = core;
  }
  // QUIC stream id (bigint); null until MsQuic assigns one to a locally opened stream.
  get id() {
    return native.streamId(this.#core.handle);
  }
  async getStats() {
    return native.streamStatistics(this.#core.handle);
  }
}

// A write completes once the native queue accepted its bytes; a full queue delays it.
class WebTransportSendStream extends WritableStream {
  #core;
  constructor(key, core) {
    if (key !== streamKey) throw new TypeError('Streams are created by libwt');
    super({
      start(controller) {
        core.send = controller;
        core.sendOpen = true;
      },
      async write(chunk) {
        let data = toBuffer(chunk);
        while (data.length) {
          const part = data.length > core.limits.piece ? data.subarray(0, core.limits.piece) : data;
          const result = native.streamSend(core.handle, part, false);
          if (result === 'accepted') data = data.subarray(part.length);
          else if (result === 'queue-full') await new Promise((resolve) => (core.waiter = resolve));
          else if (result === 'too-large') core.limits.piece = Math.max(1, part.length >> 1);
          else throw new WebTransportError(`Stream write failed: ${result}`);
        }
      },
      close() {
        core.sendOpen = false;
        const result = native.streamAction(core.handle, 0, 0);
        if (result !== 'accepted') throw new WebTransportError(`Stream finish failed: ${result}`);
      },
      abort(reason) {
        core.sendOpen = false;
        native.streamAction(core.handle, 1, abortCode(reason));
        core.wake();
      },
    });
    this.#core = core;
  }
  get id() {
    return native.streamId(this.#core.handle);
  }
  // Like browsers' sendOrder: a larger value is sent first when streams compete. It maps onto
  // MsQuic's uint16 priority as clamp(sendOrder, -32767, 32768) + 32767, so orders outside that
  // range tie at the ends; null (the default) and 0 both mean the default priority 32767.
  get sendOrder() {
    return this.#core.sendOrder;
  }
  set sendOrder(value) {
    if (value !== null && !Number.isFinite(Number(value))) throw new TypeError('Invalid sendOrder');
    this.#core.sendOrder = value === null ? null : Math.trunc(Number(value));
    const order = this.#core.sendOrder ?? 0;
    native.streamPriority(this.#core.handle, Math.min(Math.max(order, -32767), 32768) + 32767);
  }
  async getStats() {
    return native.streamStatistics(this.#core.handle);
  }
}

const pair = (core) => Object.freeze({ readable: core.readable, writable: core.writable });

class Session {
  #handle;
  #open;
  #drop;
  #dropped = 0;
  #closed = deferred();
  #draining = deferred();
  #datagrams = null; // Controller of datagrams.readable; null once cancelled or closed.
  #bidirectional = null;
  #unidirectional = null;
  constructor(key, id, handle, request, protocolVersion, open, drop) {
    if (key !== sessionKey) throw new TypeError('Session instances are created by libwt');
    this.#handle = handle;
    this.#open = open;
    this.#drop = drop;
    const readable = new ReadableStream(
      {
        start: (controller) => (this.#datagrams = controller),
        cancel: () => (this.#datagrams = null),
      },
      { highWaterMark: DatagramQueue },
    );
    const writable = new WritableStream({
      write(chunk) {
        // Like browsers, a datagram that does not fit or find room is dropped; the session's
        // send_rejected_* statistics count it.
        const result = native.send(handle, toBuffer(chunk));
        if (result === 'closed') throw sessionEnded();
        if (result === 'error') throw new WebTransportError('Datagram send failed');
      },
    });
    Object.defineProperty(this, 'id', { value: id, enumerable: true });
    Object.defineProperty(this, 'request', { value: Object.freeze(request), enumerable: true });
    Object.defineProperty(this, 'protocolVersion', { value: protocolVersion, enumerable: true });
    Object.defineProperty(this, 'ready', { value: Promise.resolve(), enumerable: true });
    Object.defineProperty(this, 'datagrams', {
      value: Object.freeze({
        get maxDatagramSize() {
          return native.maxDatagramSize(handle);
        },
        readable,
        writable,
      }),
      enumerable: true,
    });
    const incoming = (assign) =>
      new ReadableStream(
        { start: (controller) => assign(controller), cancel: () => assign(null) },
        { highWaterMark: 0 },
      );
    Object.defineProperty(this, 'incomingBidirectionalStreams', {
      value: incoming((controller) => (this.#bidirectional = controller)),
      enumerable: true,
    });
    Object.defineProperty(this, 'incomingUnidirectionalStreams', {
      value: incoming((controller) => (this.#unidirectional = controller)),
      enumerable: true,
    });
  }
  // Resolves with the close info; never rejects, unlike the browser's `closed`.
  get closed() {
    return this.#closed.promise;
  }
  // Resolves once the peer asked to end the session (DRAIN or GOAWAY); close when ready.
  get draining() {
    return this.#draining.promise;
  }
  drain() {
    native.drain(this.#handle);
  }
  close({ closeCode = 0, reason = '' } = {}) {
    if (typeof reason !== 'string') throw new TypeError('reason must be a string');
    native.close(this.#handle, errorCode(closeCode, 'closeCode'), reason);
  }
  async createBidirectionalStream({ sendOrder = null } = {}) {
    const core = this.#open(this.#handle, true);
    if (!core) throw sessionEnded();
    core.writable.sendOrder = sendOrder;
    return pair(core);
  }
  async createUnidirectionalStream({ sendOrder = null } = {}) {
    const core = this.#open(this.#handle, false);
    if (!core) throw sessionEnded();
    core.writable.sendOrder = sendOrder;
    return core.writable;
  }
  statistics() {
    const stats = native.sessionStatistics(this.#handle);
    stats.bridge_dropped_datagrams += BigInt(this.#dropped);
    return stats;
  }
  transportStatistics() {
    return native.transportStatistics(this.#handle);
  }
  async [Symbol.asyncDispose]() {
    this.close();
    await this.closed;
  }
  [dispatch](event, core) {
    if (event.type === 'datagram') {
      const queue = this.#datagrams;
      if (!queue) return;
      if (queue.desiredSize > 0) queue.enqueue(event.data);
      else {
        ++this.#dropped;
        this.#drop();
      }
    } else if (event.type === 'stream') {
      const queue = core.info.bidirectional ? this.#bidirectional : this.#unidirectional;
      if (queue) queue.enqueue(core.info.bidirectional ? pair(core) : core.readable);
      else {
        // Nobody listens anymore (the incoming stream list was cancelled): refuse the stream.
        core.readable.cancel();
        core.writable?.abort();
      }
    } else if (event.type === 'draining') this.#draining.resolve();
    else {
      this.#datagrams?.close();
      this.#datagrams = null;
      this.#bidirectional?.close();
      this.#unidirectional?.close();
      this.#closed.resolve(event.info);
    }
  }
}

const streamEvents = new Set([
  'stream-data',
  'drain',
  'finish',
  'reset',
  'stop-sending',
  'stream-close',
]);

// Event dispatch shared by Server and Client: native callbacks queue events that poll()
// turns into Session and stream state changes and endpoint events.
class Endpoint extends EventEmitter {
  #sessions = new Map();
  #streams = new Map();
  #events = [];
  #eventIndex = 0;
  #dispatching = false;
  #pollAgain = false;
  #dropped = 0;
  // Largest slice handed to the native send at once; halves whenever a send is 'too-large'.
  #limits = { piece: 64 * 1024 };
  constructor(handle) {
    super();
    this.handle = handle;
  }
  #openStream = (sessionHandle, bidirectional) => {
    const opened = native.openStream(sessionHandle, bidirectional, this.handle);
    if (opened === null) return null;
    const core = new StreamCore(this.handle, opened.handle, opened.info, this.#limits);
    this.#streams.set(opened.id, core);
    return core;
  };
  #countDrop = () => ++this.#dropped;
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
              this.#countDrop,
            );
            this.#sessions.set(event.id, session);
            this.published(session);
          } else if (event.type === 'log') {
            const { level, message, sessionId } = event;
            this.emit(
              'log',
              sessionId === undefined ? { level, message } : { level, message, sessionId },
            );
          } else if (event.type === 'stream') {
            const session = this.#sessions.get(event.info.sessionId);
            if (!session) continue;
            const core = new StreamCore(this.handle, event.handle, event.info, this.#limits);
            this.#streams.set(event.id, core);
            session[dispatch](event, core);
          } else if (streamEvents.has(event.type)) {
            const core = this.#streams.get(event.id);
            if (!core) continue;
            if (event.type === 'stream-close') this.#streams.delete(event.id);
            core[dispatch](event);
          } else if (event.type === 'failure') {
            this.failed(event.message);
            this.ended();
          } else {
            const session = this.#sessions.get(event.id);
            if (!session) continue;
            if (event.type === 'close') {
              this.#sessions.delete(event.id);
              session[dispatch](event);
              this.ended();
            } else session[dispatch](event);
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
  // A session was established; a client resolves connect(), a server emits 'session'.
  published() {}
  // The connection ended without a session (client only).
  failed() {}
  // Called after a session's close or a failure; the client stops holding the event loop.
  ended() {}
  statistics() {
    const stats = native.statistics(this.handle);
    stats.bridge_dropped_datagrams += BigInt(this.#dropped);
    return stats;
  }
}

class Server extends Endpoint {
  #started = false;
  #ref = true;
  #shutdown = null;
  constructor(config) {
    super(native.create(config));
  }
  published(session) {
    this.emit('session', session);
  }
  async start() {
    if (this.#shutdown) throw new Error('The server is shutting down');
    if (this.#started) return;
    native.start(this.handle, () => this.poll(), this.#ref);
    this.#started = true;
  }
  async stop() {
    await this.#shutdown;
    this.#started = false;
    native.stop(this.handle);
    this.poll(Infinity);
  }
  // GOAWAY and DRAIN to every session, up to `timeout` ms for sessions to end, then
  // close(closeCode, reason) for the rest. The wait happens on the thread pool, so the
  // event loop keeps delivering events (sessions can react to the drain) meanwhile.
  shutdown({ timeout = 0, closeCode = 0, reason = '' } = {}) {
    return (this.#shutdown ??= new Promise((resolve, reject) => {
      if (typeof reason !== 'string') throw new TypeError('reason must be a string');
      this.#started = false;
      native.shutdown(
        this.handle,
        errorCode(timeout, 'timeout'),
        errorCode(closeCode, 'closeCode'),
        reason,
        () => {
          this.#shutdown = null;
          try {
            this.poll(Infinity);
            resolve();
          } catch (error) {
            reject(error);
          }
        },
      );
    }).catch((error) => {
      this.#shutdown = null;
      throw error;
    }));
  }
  async [Symbol.asyncDispose]() {
    await this.stop();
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
  #pending = null;
  constructor(config) {
    super(native.createClient(config));
  }
  connect() {
    return new Promise((resolve, reject) => {
      native.connect(this.handle, () => this.poll());
      this.#pending = { resolve, reject };
    });
  }
  published(session) {
    this.#pending?.resolve(session);
    this.#pending = null;
  }
  failed(message) {
    this.#pending?.reject(new WebTransportError(message, { source: 'session' }));
    this.#pending = null;
  }
  ended() {
    native.ref(this.handle, false);
  }
  async close() {
    native.stop(this.handle);
    this.poll(Infinity);
  }
  async [Symbol.asyncDispose]() {
    await this.close();
  }
}
module.exports = {
  Server,
  Client,
  Session,
  WebTransportError,
  WebTransportReceiveStream,
  WebTransportSendStream,
};
