import { EventEmitter } from 'node:events';

export type SendResult = 'accepted' | 'too-large' | 'queue-full' | 'closed' | 'error';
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
export type SendResult = SendResult;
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
export class Stream extends EventEmitter {
  private constructor();
  /** QUIC stream id; null until MsQuic starts a locally opened stream. */
  readonly id: bigint | null;
  readonly sessionId: bigint;
  readonly bidirectional: boolean;
  /** True when opened by this side (server or client). */
  readonly local: boolean;
  send(data: Buffer, options?: { fin?: boolean }): SendResult;
  finish(): SendResult;
  reset(code?: number): void;
  stopSending(code?: number): void;
  getStatistics(): StreamStatistics;
  on(event: 'data', listener: (data: Buffer) => void): this;
  on(event: 'drain' | 'finish' | 'close', listener: () => void): this;
  on(event: 'reset' | 'stopSending', listener: (code: number | undefined) => void): this;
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
export class Session extends EventEmitter {
  private constructor();
  readonly id: bigint;
  readonly request: Request;
  /** WebTransport draft negotiated on this session: the newest one the peer advertised. */
  readonly protocolVersion: 'draft02' | 'draft07' | 'draft14';
  readonly closed: boolean;
  /**
   * Datagram limits. `maxDatagramSize` is the largest payload `send()` accepts right now. It can
   * change during the session and is 0 once closed or when datagrams are unavailable.
   */
  readonly datagrams: { readonly maxDatagramSize: number };
  send(data: Buffer): SendResult;
  /**
   * Sends CLOSE_WEBTRANSPORT_SESSION; 'close' follows when the peer finishes the CONNECT stream
   * or `closeTimeoutMs` passes. Throws RangeError for a `closeCode` outside uint32 and TypeError
   * for a non-string `reason`; `reason` is cut to 1024 bytes at a UTF-8 boundary.
   */
  close(options?: { closeCode?: number; reason?: string }): void;
  /** Sends DRAIN_WEBTRANSPORT_SESSION: asks the peer to end the session. */
  drain(): void;
  /** True once the peer asked to end the session ('draining' was emitted). */
  readonly draining: boolean;
  openBidirectionalStream(): Stream | null;
  openUnidirectionalStream(): Stream | null;
  statistics(): SessionStatistics;
  transportStatistics(): TransportStatistics;
  on(event: 'datagram', listener: (data: Buffer) => void): this;
  on(event: 'stream', listener: (stream: Stream) => void): this;
  on(event: 'close', listener: (info: SessionCloseInfo) => void): this;
  /** The peer sent DRAIN_WEBTRANSPORT_SESSION or HTTP/3 GOAWAY; emitted once. */
  on(event: 'draining', listener: () => void): this;
}
export class Server extends EventEmitter {
  constructor(config: Config);
  start(): void;
  poll(): void;
  stop(): void;
  /**
   * Blocks like `stop()`: stops accepting connections, sends GOAWAY and DRAIN, waits up to
   * `timeout` ms for sessions to end, closes the rest with `closeCode` and `reason`, then stops.
   * JavaScript does not run meanwhile, so an in-process client cannot react to the drain.
   */
  shutdown(options?: { timeout?: number; closeCode?: number; reason?: string }): void;
  ref(): this;
  unref(): this;
  reloadCertificate(cert: string, key: string): void;
  statistics(): EndpointStatistics;
  on(event: 'session', listener: (session: Session) => void): this;
  on(event: 'close', listener: (session: Session) => void): this;
  on(event: 'log', listener: (record: LogRecord) => void): this;
}
export class Client extends EventEmitter {
  constructor(config: ClientConfig);
  /** Starts connecting; throws for invalid configuration or a connection in progress or open. */
  connect(): void;
  poll(): void;
  /** Closes the connection; a session that was published emits 'close'. */
  close(): void;
  statistics(): EndpointStatistics;
  on(event: 'session', listener: (session: Session) => void): this;
  on(event: 'close', listener: (session: Session) => void): this;
  /** The connection ended without a session (handshake, certificate, rejection, close). */
  on(event: 'failure', listener: (reason: string) => void): this;
  on(event: 'log', listener: (record: LogRecord) => void): this;
}
