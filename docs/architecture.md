# Architecture

libwt is a C++17 library, shared by default and optionally static (`wt`, exported as `libwt::wt`). MsQuic owns QUIC,
TLS, UDP transport, and transport worker threads. libwt implements the HTTP/3
control and request handling needed to establish a WebTransport session carrying datagrams and streams,
as a server or as a client.

```mermaid
flowchart LR
    Peer[WebTransport peer] <-->|QUIC / TLS / UDP| MsQuic
    MsQuic <--> Protocol[HTTP/3 and QPACK handling]
    Protocol <--> Session[libwt Session]
    Session <--> Streams[libwt Streams]
    Session <--> CPP[C++ callbacks]
    Streams <--> CPP
    Streams <--> Bridge
    Session <--> Bridge[Node native event queue]
    Bridge -->|wake-up per batch| JS[JavaScript EventEmitter]
    ServerRole[libwt Server] -->|listener, admission, TLS| MsQuic
    ClientRole[libwt Client] -->|connect, CONNECT, certificate check| MsQuic
```

## Directory structure

```text
include/libwt/       Public C++ headers: server, client, session, configuration, statistics
src/Common/         Shared endpoint state, connections, streams, HTTP/3, QPACK, statistics
src/Server/         Listener, TLS configuration and rotation, CONNECT admission
src/Client/         Client connection, CONNECT request, response handling and certificate callback
bindings/node/      Node-API addon, CommonJS wrapper, declarations, unit tests
examples/           Native and Node echo servers and a browser client
tests/              Native tests, Python clients, Node fixtures, CMake consumers
cmake/              Installed CMake package configuration template
third_party/        Vendored ls-qpack and xxHash sources and attribution
scripts/            Repository formatting driver
.github/workflows/  Linux build, format, interoperability, and consumer checks
docs/               Build, API, architecture, and contributor documentation
```

`build/` is generated and ignored. The default dependency checkout is under
`build/_deps/`. The root npm package supplies formatting tools; it is separate
from the local package in `bindings/node/`.

## Components

| Component                      | Responsibility                                                                   |
| ------------------------------ | -------------------------------------------------------------------------------- |
| `include/libwt/Server.hpp`     | Public `Server`, `ServerConfig`, admission and logging callbacks                 |
| `include/libwt/Client.hpp`     | Public `Client` and `ClientConfig`, certificate and failure callbacks            |
| `include/libwt/Session.hpp`    | Shared public types: `Session`, `Stream`, `EndpointConfig`, events               |
| `include/libwt/Statistics.hpp` | Public server, session, stream, and transport snapshots                          |
| `src/Server/Server.cpp`        | Listener lifecycle, connection limit, TLS configuration and rotation             |
| `src/Server/Admission.cpp`     | CONNECT admission (`on_request`) and HTTP rejection responses                    |
| `src/Server/ServerImpl.hpp`    | `Server::Impl`: the server role of the shared endpoint                           |
| `src/Client/Client.cpp`        | Client connection, CONNECT request, response handling, certificate callback      |
| `src/Common/Endpoint.hpp`      | Internal endpoint, connection, stream, session, and send-buffer state            |
| `src/Common/Endpoint.cpp`      | Logging, common MsQuic settings, registration and endpoint shutdown              |
| `src/Common/Connection.cpp`    | MsQuic callbacks, session publication, datagrams, shutdown, transport samples    |
| `src/Common/Stream.cpp`        | WebTransport streams: signal parsing, send queue, flow control, lifecycle        |
| `src/Common/Http3Protocol.cpp` | Incremental stream/frame parsing, SETTINGS, CONNECT, close capsules              |
| `src/Common/Http3Utils.*`      | QUIC variable integers, frames, SETTINGS, CONNECT request/response, fixed limits |
| `src/Common/QpackUtils.cpp`    | Bounded request/response header decoding and validation through ls-qpack         |
| `src/Common/Statistics.hpp`    | Atomic counters and snapshot construction                                        |
| `bindings/node/addon.cpp`      | Node-API handles, native event queues, configuration and value conversion        |
| `bindings/node/index.js`       | Event dispatch, session identity, WHATWG streams                                 |
| `bindings/node/index.d.ts`     | Public TypeScript declarations                                                   |

MsQuic is normally fetched at the commit recorded in `CMakeLists.txt`. ls-qpack and
xxHash are compiled into a private static codec target and linked into `wt`.
Applications do not need to include their headers.

## Connection and session lifecycle

### Server

1. The listener checks the configured connection limit and assigns a TLS configuration.
2. After the QUIC handshake, the server sends its HTTP/3 settings.
3. A CONNECT request is decoded and held until peer settings are available.
4. Protocol negotiation and application admission must both succeed. Missing native
   `on_request` callbacks reject requests. The Node binding supplies exact-match filters.
5. The server creates session state and queues HTTP 200 before publishing the session.
   If the response cannot be queued, no session or close callback is published.
6. Datagram payloads are associated with the CONNECT stream using the HTTP/3 quarter-stream ID.
7. Streams are associated with the session by its CONNECT stream ID (see [streams](#streams)).
8. `Session::Close(code, reason)` sends a CLOSE_WEBTRANSPORT_SESSION capsule and FIN on the
   CONNECT stream and sets the connection idle timeout to `close_timeout_ms`. The session ends
   when the peer's FIN arrives (the connection is then closed with `H3_NO_ERROR`) or the
   timeout expires. A peer close capsule (answered with FIN) or request-stream closure also
   ends the session. `on_close` receives the first recorded cause.
9. `Server::Shutdown` stops the listener, sends GOAWAY on each control stream and a DRAIN
   capsule on each CONNECT stream, rejects later CONNECTs, waits on `connections_changed`,
   then closes the remaining sessions with step 8 and runs `Stop()`.

### Client

1. `Connect` validates the configuration and starts the QUIC connection without blocking.
   The leaf certificate is checked by `verify_certificate` when set, otherwise by the system trust store.
2. The client sends its HTTP/3 SETTINGS, without ENABLE_CONNECT_PROTOCOL.
3. It waits for the server's SETTINGS, which must confirm datagrams and at least one
   WebTransport draft (see [Protocol scope and limits](#protocol-scope-and-limits)).
4. It sends an extended CONNECT with `:protocol=webtransport`, adding
   `sec-webtransport-http3-draft02: 1` only when the server advertised draft-02.
5. HTTP 200 publishes the session through `on_session`. A handshake, certificate, SETTINGS,
   or non-200 failure calls `on_failure` instead; neither `on_session` nor `on_close` runs.
6. Datagrams, streams, and close capsules follow the server rules. Server-opened streams reach
   the session's stream handler. A DRAIN capsule or GOAWAY calls the drain handler once; GOAWAY
   with an ID at or below the CONNECT stream's before the 200 fails with "server is going away".
7. A published session ends through `Close()`, a CLOSE capsule, or connection loss, and
   `on_close` runs with the cause (see [session end](api.md#session-end)). `Client::Close()` waits for callbacks.

The server owns active connections, and each connection owns its active session.
Public session handles use shared ownership; their operations refer back to a
connection through weak references. A retained session can therefore outlive
connection shutdown or server destruction, preserving counters and request metadata.

Native callbacks run on transport threads. Callbacks for different connections may
run concurrently. `Stop()` stops admission, shuts down connections, waits for
callbacks, and releases MsQuic resources. Clients with equal MsQuic settings share one
process-wide, reference-counted API, registration, and configuration (the system CA store is
loaded once); `Client::Close()` drains only its own connections, and the last client releases
the shared state. See [callback rules](api.md#callbacks-and-threading).

## Streams

Streams follow draft-ietf-webtrans-http3 framing, identical for drafts 02,
07 and 14. A client bidirectional stream begins with the WEBTRANSPORT_STREAM signal
`0x41` and a session ID; a unidirectional stream begins with stream type `0x54` and
a session ID. The ID is the CONNECT stream ID, so it selects the session. Server-opened
streams write the same prefix before application data. Streams are byte streams with
no message boundaries.

- The QUIC stream limit holds clients at `max_incoming_*` concurrent streams; any stream
  beyond it, or arriving with no stream handler set, is reset with `H3_REQUEST_REJECTED`
  (`0x10b`); streams for an unknown or closed session with `WEBTRANSPORT_SESSION_GONE`
  (`0x170d7b68`).
- Each stream has a send queue bounded by `stream_send_queue_bytes`; MsQuic stream
  flow control applies underneath. A stream without a data handler stops receiving
  and the peer is held back by flow control.
- Application error codes map to HTTP/3 codes `0x52e4a40fa8db + n + n/0x1e`.
- The CLOSE capsule carries a 4-byte code and a UTF-8 reason of at most 1024 bytes; a longer
  capsule is a protocol error and a longer local reason is cut at a character boundary.
- Ending a session resets every stream with `WEBTRANSPORT_SESSION_GONE` and delivers
  each stream's `Closed` event before the session's `on_close`.

See the [C++ API](api.md#streams) for semantics.

## Protocol scope and limits

- ALPN is `h3`; CONNECT requires `:method=CONNECT`, `:protocol=webtransport`,
  `:scheme=https`, a nonempty authority, and a path beginning with `/`.
- HTTP datagrams and the WebTransport settings of drafts 02, 07 and 14 are advertised by
  both sides, each with value 1 (one session per connection). Only the handshake
  differs between the drafts; streams, capsules and error codes are identical. The
  newest draft the peer advertised is recorded as `Session::GetProtocolVersion()`.
  This is not a claim of support for every WebTransport protocol revision.

  | Draft | SETTINGS identifier                               | Value rule     | Used by               |
  | ----- | ------------------------------------------------- | -------------- | --------------------- |
  | 02    | `SETTINGS_ENABLE_WEBTRANSPORT` `0x2b603742`       | 0 or 1         | Chrome, Edge, Firefox |
  | 07    | `SETTINGS_WEBTRANSPORT_MAX_SESSIONS` `0xc671706a` | greater than 0 | Safari                |
  | 14    | `SETTINGS_WT_MAX_SESSIONS` `0x14e9cd29`           | greater than 0 | Safari                |

  Draft-02 clients send `sec-webtransport-http3-draft02: 1`, and the server then
  answers `sec-webtransport-http3-draft: draft02`; later drafts use neither header.

- Only one session can be accepted during a connection's lifetime. A further
  CONNECT is reset, including after the first accepted session has ended.
- Server push and ordinary HTTP request serving are unsupported.
- QPACK dynamic table capacity and blocked-stream count are zero. Headers use the
  static table or literals; dynamic-table instructions are restricted accordingly.
- Connection migration and TLS session resumption are disabled in the MsQuic configuration.
- CLOSE capsules end sessions. DRAIN capsules (empty payload) and GOAWAY frames call the
  session's drain handler; they never end a session by themselves. Unknown capsules and
  draft flow-control capsules are ignored.

The following constants are internal implementation limits, not configuration options.
Tracked peer streams cannot exceed the advertised QUIC limits, which derive from
`max_incoming_bidirectional_streams` + 1 (CONNECT stream) and
`max_incoming_unidirectional_streams` + 3 (HTTP/3 control and QPACK streams):

| Limit                                                  | Value                      |
| ------------------------------------------------------ | -------------------------- |
| Buffered stream input or capsule data                  | 32,768 bytes per buffer    |
| Parsed HTTP/3 frame payload / decoded header budget    | 16,384 bytes               |
| Advertised peer bidirectional / unidirectional streams | `max_incoming_*` + 1 / + 3 |
| Pending sends per connection, including control sends  | 64                         |
| Application datagram absolute size ceiling             | 65,535 bytes               |
| Connection flow-control window                         | 256 KiB                    |
| Default stream receive window                          | 32 KiB                     |

The negotiated datagram limit and path MTU usually impose a much smaller payload
limit than the absolute ceiling. The HTTP/3 identifier also consumes space.
`Session::MaxDatagramSize()` reports the payload limit that applies right now, which
can change during the session; it is not a guaranteed maximum.

Node adds separate bounded queues for datagrams, logs, and lifecycle events; see
[Node queue behavior](node.md#event-delivery-and-queue-limits).
