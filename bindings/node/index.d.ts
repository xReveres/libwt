import { EventEmitter } from 'node:events';

export interface Request {
  readonly authority: string;
  readonly path: string;
  readonly origin: string;
  readonly peerAddress: string;
  readonly peerPort: number;
}
export interface LogRecord {
  level: 'error' | 'warning' | 'info' | 'debug';
  message: string;
  sessionId?: bigint;
}
/** Settings shared by Server and Client. */
export interface EndpointConfig {
  idleTimeoutMs?: number;
  handshakeTimeoutMs?: number;
  /** Wait for the peer's FIN after `session.close()` before closing the connection (default 1000). */
  closeTimeoutMs?: number;
  maxPendingDatagrams?: number;
  maxIncomingBidirectionalStreams?: number;
  maxIncomingUnidirectionalStreams?: number;
  streamSendQueueBytes?: number;
  /** Records less severe than this are not delivered to `'log'` listeners (default 'warning'). */
  logLevel?: 'error' | 'warning' | 'info' | 'debug';
}
export interface Config extends EndpointConfig {
  bindAddress?: string;
  port?: number;
  certificateFile?: string;
  privateKeyFile?: string;
  maxConnections?: number;
  path?: string;
  origin?: string;
  authority?: string;
}
export type ServerConfig = Config;
/** As the browser's WebTransportHash: a SHA-256 of the server's DER certificate. */
export interface CertificateHash {
  algorithm: 'sha-256';
  /** 32 bytes, or 64 hexadecimal characters. */
  value: ArrayBufferView | ArrayBuffer | string;
}
export interface ClientConfig extends EndpointConfig {
  /** https://host[:port]/path; the port defaults to 443. */
  url: string;
  origin?: string;
  /** When set, the certificate must match one hash; otherwise the system trust store validates. */
  serverCertificateHashes?: CertificateHash[];
}
export interface EndpointStatistics {
  connections_accepted: bigint;
  connections_rejected: bigint;
  connections_connected: bigint;
  connections_closed: bigint;
  active_connections: bigint;
  sessions_accepted: bigint;
  sessions_rejected: bigint;
  sessions_closed: bigint;
  active_sessions: bigint;
  datagrams_received: bigint;
  bytes_received: bigint;
  datagrams_ignored: bigint;
  datagrams_sent: bigint;
  bytes_sent: bigint;
  send_rejected_too_large: bigint;
  send_rejected_queue_full: bigint;
  send_rejected_closed: bigint;
  send_errors: bigint;
  datagrams_acknowledged: bigint;
  datagrams_lost: bigint;
  datagrams_canceled: bigint;
  callback_errors: bigint;
  protocol_errors: bigint;
  certificate_reloads: bigint;
  certificate_reload_errors: bigint;
  streams_opened: bigint;
  streams_accepted: bigint;
  streams_rejected: bigint;
  streams_closed: bigint;
  active_streams: bigint;
  stream_bytes_received: bigint;
  stream_chunks_received: bigint;
  stream_bytes_sent: bigint;
  stream_sends: bigint;
  stream_send_rejected_too_large: bigint;
  stream_send_rejected_queue_full: bigint;
  stream_send_rejected_closed: bigint;
  stream_send_errors: bigint;
  stream_queued_bytes: bigint;
  bridge_dropped_datagrams: bigint;
  bridge_dropped_logs: bigint;
}
export interface SessionStatistics {
  datagrams_received: bigint;
  bytes_received: bigint;
  datagrams_sent: bigint;
  bytes_sent: bigint;
  send_rejected_too_large: bigint;
  send_rejected_queue_full: bigint;
  send_rejected_closed: bigint;
  send_errors: bigint;
  datagrams_acknowledged: bigint;
  datagrams_lost: bigint;
  datagrams_canceled: bigint;
  callback_errors: bigint;
  streams_opened: bigint;
  streams_accepted: bigint;
  streams_rejected: bigint;
  streams_closed: bigint;
  active_streams: bigint;
  stream_bytes_received: bigint;
  stream_chunks_received: bigint;
  stream_bytes_sent: bigint;
  stream_sends: bigint;
  stream_send_rejected_too_large: bigint;
  stream_send_rejected_queue_full: bigint;
  stream_send_rejected_closed: bigint;
  stream_send_errors: bigint;
  stream_queued_bytes: bigint;
  bridge_dropped_datagrams: bigint;
}
export interface StreamStatistics {
  bytes_received: bigint;
  chunks_received: bigint;
  bytes_sent: bigint;
  sends: bigint;
  send_rejected_too_large: bigint;
  send_rejected_queue_full: bigint;
  send_rejected_closed: bigint;
  send_errors: bigint;
  queued_bytes: bigint;
  callback_errors: bigint;
}
export type Statistics = EndpointStatistics;
export interface TransportStatistics {
  available: boolean;
  rtt_us: bigint;
  min_rtt_us: bigint;
  max_rtt_us: bigint;
  congestion_window_bytes: bigint;
  path_mtu: bigint;
  packets_sent: bigint;
  packets_received: bigint;
  suspected_lost_packets: bigint;
  spurious_lost_packets: bigint;
  udp_bytes_sent: bigint;
  udp_bytes_received: bigint;
  receive_dropped_packets: bigint;
  receive_decryption_failures: bigint;
}
export interface SessionCloseInfo {
  cause:
    | 'local'
    | 'peer'
    | 'peer-stream-ended'
    | 'idle-timeout'
    | 'connection-lost'
    | 'protocol-error'
    | 'endpoint-stopped';
  /** WebTransport application code; 0 unless `cause` is 'local' or 'peer'. */
  closeCode: number;
  /** UTF-8, at most 1024 bytes. */
  reason: string;
  /** HTTP/3 error code or QUIC status for transport and protocol causes. */
  transportError?: bigint;
}
/** As the browser's WebTransportError: a DOMException with the stream error code, if any. */
export class WebTransportError extends DOMException {
  constructor(
    message?: string,
    options?: { source?: 'stream' | 'session'; streamErrorCode?: number | null },
  );
  readonly source: 'stream' | 'session';
  /** Application code of a reset or STOP_SENDING (uint32); null when there is none. */
  readonly streamErrorCode: number | null;
}
/** Incoming bytes of one stream; reading slower than they arrive pauses native receive. */
export class WebTransportReceiveStream extends ReadableStream<Buffer> {
  private constructor();
  /** QUIC stream id; null until MsQuic starts a locally opened stream. Not in browsers. */
  readonly id: bigint | null;
  getStats(): Promise<StreamStatistics>;
  /** cancel(reason) sends STOP_SENDING with `reason.streamErrorCode` (default 0). */
}
/** Outgoing bytes of one stream; a write waits while the native send queue is full. */
export class WebTransportSendStream extends WritableStream<Uint8Array> {
  private constructor();
  readonly id: bigint | null;
  /**
   * Larger values are sent first when streams of one connection compete (no sendGroup). Mapped
   * onto MsQuic's uint16 priority as `clamp(sendOrder, -32767, 32768) + 32767`; `null` (default)
   * and 0 are the default priority. Fractions are truncated; non-numbers throw TypeError.
   */
  sendOrder: number | null;
  getStats(): Promise<StreamStatistics>;
  /** close() sends FIN; abort(reason) resets with `reason.streamErrorCode` (default 0). */
}
export interface WebTransportBidirectionalStream {
  readonly readable: WebTransportReceiveStream;
  readonly writable: WebTransportSendStream;
}
export interface SessionDatagrams {
  /**
   * Largest payload that is sent now. It can change during the session and is 0 once closed or
   * when datagrams are unavailable.
   */
  readonly maxDatagramSize: number;
  /** Datagrams queue up to 1024; more are dropped and counted in `bridge_dropped_datagrams`. */
  readonly readable: ReadableStream<Buffer>;
  /** Like browsers, a datagram that is too large or finds the send queue full is dropped. */
  readonly writable: WritableStream<Uint8Array>;
}
export class Session {
  private constructor();
  readonly id: bigint;
  readonly request: Request;
  /** WebTransport draft negotiated on this session: the newest one the peer advertised. */
  readonly protocolVersion: 'draft02' | 'draft07' | 'draft14';
  /** Already resolved: libwt publishes a session once it is established. */
  readonly ready: Promise<void>;
  /** Resolves when the session ends. Unlike browsers it never rejects; see `cause`. */
  readonly closed: Promise<SessionCloseInfo>;
  /** Resolves once the peer asked to end the session (DRAIN or GOAWAY). */
  readonly draining: Promise<void>;
  readonly datagrams: SessionDatagrams;
  readonly incomingBidirectionalStreams: ReadableStream<WebTransportBidirectionalStream>;
  readonly incomingUnidirectionalStreams: ReadableStream<WebTransportReceiveStream>;
  /** Rejects with WebTransportError when the session is closed. */
  createBidirectionalStream(options?: {
    sendOrder?: number | null;
  }): Promise<WebTransportBidirectionalStream>;
  createUnidirectionalStream(options?: {
    sendOrder?: number | null;
  }): Promise<WebTransportSendStream>;
  /**
   * Sends CLOSE_WEBTRANSPORT_SESSION; `closed` resolves when the peer finishes the CONNECT stream
   * or `closeTimeoutMs` passes. Throws RangeError for a `closeCode` outside uint32 and TypeError
   * for a non-string `reason`; `reason` is cut to 1024 bytes at a UTF-8 boundary.
   */
  close(options?: { closeCode?: number; reason?: string }): void;
  /** Sends DRAIN_WEBTRANSPORT_SESSION: asks the peer to end the session. */
  drain(): void;
  statistics(): SessionStatistics;
  transportStatistics(): TransportStatistics;
  [Symbol.asyncDispose](): Promise<void>;
}
export class Server extends EventEmitter {
  constructor(config: Config);
  /** Rejects for invalid credentials or a bind failure. */
  start(): Promise<void>;
  poll(): void;
  stop(): Promise<void>;
  /**
   * Stops accepting connections, sends GOAWAY and DRAIN, waits up to `timeout` ms for sessions to
   * end, closes the rest with `closeCode` and `reason`, then stops. The wait does not block
   * JavaScript, so in-process clients can react to the drain.
   */
  shutdown(options?: { timeout?: number; closeCode?: number; reason?: string }): Promise<void>;
  ref(): this;
  unref(): this;
  reloadCertificate(cert: string, key: string): void;
  statistics(): EndpointStatistics;
  on(event: 'session', listener: (session: Session) => void): this;
  on(event: 'log', listener: (record: LogRecord) => void): this;
  [Symbol.asyncDispose](): Promise<void>;
}
export class Client extends EventEmitter {
  constructor(config: ClientConfig);
  /**
   * Resolves with the established session. Rejects with WebTransportError (source 'session') when
   * the connection ends without one (handshake, certificate, SETTINGS, a non-200 response such as
   * 403, or `close()`), and with a plain Error for invalid configuration or a connection in
   * progress or open.
   */
  connect(): Promise<Session>;
  poll(): void;
  /** Closes the connection; the session's `closed` resolves. */
  close(): Promise<void>;
  statistics(): EndpointStatistics;
  on(event: 'log', listener: (record: LogRecord) => void): this;
  [Symbol.asyncDispose](): Promise<void>;
}
