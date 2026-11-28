# C++ API

Public headers are [`Server.hpp`](../include/libwt/Server.hpp) for the server,
[`Client.hpp`](../include/libwt/Client.hpp) for the client,
[`Session.hpp`](../include/libwt/Session.hpp) for shared types, and
[`Statistics.hpp`](../include/libwt/Statistics.hpp), in namespace `libwt`.
`Server.hpp` includes `Session.hpp`, so existing includes keep working.
Link against `libwt::wt`. `Server`, `Client`, `Session`, and `Stream` are noncopyable; applications receive
sessions as `SessionPtr` and streams as `StreamPtr`, aliases for `std::shared_ptr`.

## Minimal echo server

Save this as `main.cpp` and use one of the [CMake consumer configurations](building.md#install-and-consume-from-cmake).
Run the resulting program with a PEM certificate and private key as arguments.
It listens on `127.0.0.1:4433` until Enter is pressed or standard input closes.

```cpp
#include <libwt/Server.hpp>
#include <iostream>

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        std::cerr << "Usage: my_server CERT KEY\n";
        return 2;
    }
    libwt::ServerConfig config;
    config.certificate_file = argv[1];
    config.private_key_file = argv[2];
    config.on_request = [](const libwt::Request &request) {
        return request.path == "/echo";
    };
    config.on_session = [](const libwt::SessionPtr &session) {
        session->SetDatagramHandler([](libwt::Session &active, const uint8_t *data, size_t size) {
            const auto result = active.SendDatagram(data, size);
            if (result != libwt::SendResult::Accepted)
                active.Close();
        });
    };
    libwt::Server server(config);
    std::string error;
    if (!server.Start(error))
    {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << "Listening on 127.0.0.1:4433; press Enter to stop.\n";
    std::cin.get();
    server.Stop();
}
```

This example accepts any origin and authority at `/echo`. Use those request fields
in `on_request` when your application needs stricter admission.

## Server configuration

`Server(ServerConfig config)` stores its configuration by value. Runtime settings
are supplied through this object; the native library reads no application-specific
environment variables or configuration files.

| Field                                 | Default       | Meaning                                                                              |
| ------------------------------------- | ------------- | ------------------------------------------------------------------------------------ |
| `bind_address`                        | `"127.0.0.1"` | Numeric IPv4 or IPv6 address; `"::1"` listens on IPv6 loopback, `"::"` is dual-stack |
| `port`                                | `4433`        | UDP port (`uint16_t`)                                                                |
| `certificate_file`                    | Empty         | PEM certificate file, required to start                                              |
| `private_key_file`                    | Empty         | PEM private key file, required to start                                              |
| `idle_timeout_ms`                     | `30000`       | Passed to MsQuic as the connection idle timeout                                      |
| `handshake_timeout_ms`                | `5000`        | Passed to MsQuic as the handshake idle timeout                                       |
| `max_connections`                     | `1024`        | Maximum tracked connections; must be positive                                        |
| `max_incoming_bidirectional_streams`  | `16`          | Concurrent client-opened bidirectional streams per session; `0` disables             |
| `max_incoming_unidirectional_streams` | `16`          | Concurrent client-opened unidirectional streams per session; `0` disables            |
| `stream_send_queue_bytes`             | `256 KiB`     | Per-stream bound on bytes accepted by `Send` and not yet completed by MsQuic         |
| `default_stream_priority`             | `0x7FFF`      | Send priority of every new stream, local or peer-opened (see `Stream::SetPriority`)  |
| `close_timeout_ms`                    | `1000`        | How long `Session::Close` waits for the peer's FIN; see [session end](#session-end)  |
| `on_request`                          | Unset         | `bool(const Request&)`; unset or false rejects CONNECT with 403                      |
| `on_session`                          | Unset         | `void(const SessionPtr&)`; called after HTTP 200 is queued and sending is enabled    |
| `on_close`                            | Unset         | `void(const SessionPtr&, const SessionCloseInfo&)`; a published session ended        |
| `on_log`                              | Unset         | `void(const LogRecord&)`; records at or above `log_level`                            |
| `log_level`                           | `Warning`     | `LogLevel::Error`, `Warning`, `Info` or `Debug`; less severe records are dropped     |

`ServerConfig` extends `EndpointConfig`. The timeout, stream-limit, send-queue, and
`on_session`/`on_close`/`on_log` fields are shared with `ClientConfig`.

The advertised QUIC stream limits derive from the two `max_incoming_*` fields, so clients
wait for a free slot; a stream that still exceeds the limit is reset with `H3_REQUEST_REJECTED`.

`Request` contains `authority`, `path`, `origin`, `peer_address`, and `peer_port`.
An absent Origin header produces an empty `origin`. These are decoded request
values and the remote network endpoint, not an authenticated application identity.
Only these fields are exposed; there is no public arbitrary-header collection.

`LogRecord` contains `level` (`LogLevel`), `message`,
and optional `session_id`. No default logger writes messages for the application.
`Info` records listener start/stop and accepted CONNECTs with the negotiated draft; `Debug`
adds peer SETTINGS, datagram limit changes and stream start/end.

## Server operations

| Method                                                                                        | Behavior                                                                                                 |
| --------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------- |
| `bool Start(std::string &error)`                                                              | Starts listening; returns false with an error message on failure. Repeated start while running succeeds. |
| `void Stop()`                                                                                 | Stops admission and waits for connection shutdown and callbacks. Repeated calls are harmless.            |
| `void Shutdown(uint32_t timeout_ms, uint32_t code = 0, std::string_view reason = {})`         | Graceful `Stop()`; see [graceful shutdown](#graceful-shutdown).                                          |
| `EndpointStatistics GetStatistics() const`                                                    | Returns a race-free snapshot of server counters.                                                         |
| `bool ReloadCertificate(const std::string &cert, const std::string &key, std::string &error)` | Loads replacement credentials transactionally for new connections. Requires a running server.            |
| Destructor                                                                                    | Calls `Stop()`.                                                                                          |

#### Graceful shutdown

`Shutdown(timeout_ms, code, reason)` blocks like `Stop()` and is meant for rolling restarts.
It stops the listener, then sends HTTP/3 GOAWAY on every connection (carrying the ID of the
first CONNECT stream the server will not process: the session's plus 4, or 0 without a
session) and DRAIN_WEBTRANSPORT_SESSION on every session. A CONNECT arriving afterwards is
reset with `H3_REQUEST_REJECTED`, and new connections are refused. It waits up to
`timeout_ms` for the connections to end; a well-behaved peer reacts to the drain by closing
its session. Sessions still open then get `Close(code, reason)` (locally `EndpointStopped`
with that code and reason, the peer sees `PeerClose`), the server waits up to
`close_timeout_ms` for the peers' FINs, and finally behaves like `Stop()`. A client that
receives GOAWAY with an ID at or below its CONNECT stream before the 200 response fails with
"server is going away".

On successful start or reload, `error` is cleared. A failed reload preserves the
previous credentials. Existing sessions remain open after a successful reload.
Stopping and restarting the same server object preserves its statistics and
session ID sequence; successful rotation also updates the paths used on restart.

## Client configuration

`Client(ClientConfig config)` stores its configuration by value. `ClientConfig` extends
`EndpointConfig`: the timeouts, incoming stream limits, `stream_send_queue_bytes`, and
`on_close`/`on_log`/`log_level` behave as in the [server table](#server-configuration). `on_session`
runs after HTTP 200 arrives.

| Field                | Default  | Meaning                                                                                                                                                                                                                                       |
| -------------------- | -------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `url`                | Required | `https://host[:port]/path`; the port defaults to `443`; an IPv6 literal is bracketed, `https://[::1]:4433/`                                                                                                                                   |
| `origin`             | Empty    | Sent as the `origin` header when nonempty                                                                                                                                                                                                     |
| `verify_certificate` | Unset    | `bool(const uint8_t *der, size_t size)`; receives the leaf certificate during the handshake and replaces trust-store validation when set. The library does no hashing: pin a SHA-256 hash here, as a browser's `serverCertificateHashes` does |
| `on_failure`         | Unset    | `void(const std::string &reason)`; handshake, certificate, SETTINGS, or non-200 CONNECT failure, or `Close()` before a session. Neither `on_session` nor `on_close` is called afterwards                                                      |

`Client` creates one QUIC connection carrying one session. `Session::GetRequest` returns the
request that was sent, with the server's host and port.

## Client operations

| Method                                     | Behavior                                                                                                                                                                                                            |
| ------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `bool Connect(std::string &error)`         | Starts connecting and returns at once; the result arrives through `on_session` or `on_failure`. Returns false with `error` for invalid configuration, a start failure, or a connection already in progress or open. |
| `void Close()`                             | Closes the connection and waits for all callbacks; do not call it from a callback.                                                                                                                                  |
| `EndpointStatistics GetStatistics() const` | Returns an `EndpointStatistics` snapshot, as on the server.                                                                                                                                                         |

## Session operations

Session operations apply to server and client sessions alike.

| Method                                                        | Behavior                                                                                       |
| ------------------------------------------------------------- | ---------------------------------------------------------------------------------------------- |
| `SendResult SendDatagram(const void *data, size_t size)`      | Copies and queues a payload or returns an immediate rejection reason.                          |
| `void Close(uint32_t code = 0, std::string_view reason = {})` | Sends the CLOSE capsule and FIN; asynchronous, see [session end](#session-end).                |
| `std::optional<SessionCloseInfo> GetCloseInfo() const`        | `nullopt` until `on_close` is called, then the same info.                                      |
| `void Drain()`                                                | Sends DRAIN_WEBTRANSPORT_SESSION: asks the peer to end the session; the session stays open.    |
| `bool IsDraining() const`                                     | True once the peer's DRAIN or GOAWAY arrived.                                                  |
| `void SetDrainHandler(DrainHandler handler)`                  | `void(Session&)`, called once when the peer's DRAIN or GOAWAY arrives. Set it in `on_session`. |
| `uint64_t Id() const`                                         | Session identifier assigned by its server; distinct from the QUIC stream ID.                   |
| `const Request &GetRequest() const`                           | Immutable metadata valid while the session object remains alive.                               |
| `ProtocolVersion GetProtocolVersion() const`                  | `Draft02`, `Draft07` or `Draft14`: the newest draft the peer advertised.                       |
| `void SetDatagramHandler(DatagramHandler handler)`            | Replaces the receive handler; an empty handler disables application delivery.                  |
| `void SetStreamHandler(StreamHandler handler)`                | Receives client-opened streams; without one they are rejected. See [streams](#streams).        |
| `StreamPtr OpenBidirectionalStream()`                         | Opens a server stream; `nullptr` if the session is closed.                                     |
| `StreamPtr OpenUnidirectionalStream()`                        | Opens a send-only server stream; `nullptr` if the session is closed.                           |
| `SessionStatistics GetStatistics() const`                     | Session counters retained after close.                                                         |
| `TransportStatistics GetTransportStatistics() const`          | Live transport sample, or `available=false` when unavailable.                                  |

`DatagramHandler` is `void(Session&, const uint8_t*, size_t)`. Receive memory is
borrowed for that invocation only; copy it if another thread or later operation
needs it. Outgoing payloads are copied before the send call returns. Empty
datagrams are permitted; a null pointer with a nonzero size is an error.

| `SendResult` | Meaning                                                                                |
| ------------ | -------------------------------------------------------------------------------------- |
| `Accepted`   | MsQuic accepted the send for processing; no delivery guarantee.                        |
| `TooLarge`   | Absolute or negotiated datagram size limit exceeded.                                   |
| `QueueFull`  | Pending-send limit reached or MsQuic reports insufficient memory.                      |
| `Closed`     | Session/connection closed, closing, or sending unavailable.                            |
| `Error`      | Invalid payload pointer, unexpected transport failure, or allocation failure in libwt. |

Rejection checks have an implementation order: callers should not treat a return
value as a complete description of every invalid condition. For example, an
oversized payload can return `TooLarge` even during shutdown.

Retaining a `SessionPtr` after shutdown is supported. Its counters and metadata
remain accessible, normal sends return `State`, transport samples are unavailable,
and `Close()` is harmless. Dropping an application handle does not itself close a
session because the active connection retains it.

## Streams

Sessions carry bidirectional and unidirectional streams alongside datagrams, using
the HTTP/3 framing of draft-ietf-webtrans-http3 (the same for drafts 02, 07 and 14).
Server-opened streams are bidirectional or send-only; client-opened ones are
bidirectional or receive-only. Install a stream handler in `on_session` so no stream
is missed; without one, incoming streams are rejected and counted in `streams_rejected`.

```cpp
config.on_session = [](const libwt::SessionPtr &session) {
    session->SetStreamHandler([](libwt::Session &, const libwt::StreamPtr &stream) {
        stream->SetEventHandler([](libwt::Stream &, const libwt::StreamEvent &event) {
            // Finished, Reset, StopSending, Drained, then Closed (final).
        });
        stream->SetDataHandler([](libwt::Stream &active, const uint8_t *data, size_t size) {
            active.Send(data, size); // Echo; a bidirectional stream.
        });
    });
};
```

| Method                                                       | Behavior                                                                                                                                                                                             |
| ------------------------------------------------------------ | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `uint64_t Id() const`                                        | QUIC stream ID; `UINT64_MAX` for a server-opened stream until MsQuic starts it                                                                                                                       |
| `uint64_t SessionId() const`                                 | ID of the owning session                                                                                                                                                                             |
| `bool IsBidirectional() const`, `IsLocal() const`            | Stream direction; whether the server opened it                                                                                                                                                       |
| `SendResult Send(data, size, fin = false)`                   | Copies and queues data; `fin` finishes the send side afterwards                                                                                                                                      |
| `SendResult Finish()`                                        | Finishes the send side (FIN)                                                                                                                                                                         |
| `void Reset(uint32_t code = 0)`                              | Abruptly ends the send side (RESET_STREAM)                                                                                                                                                           |
| `void StopSending(uint32_t code = 0)`                        | Asks the peer to stop sending (STOP_SENDING)                                                                                                                                                         |
| `void SetDataHandler(DataHandler handler)`                   | `void(Stream&, const uint8_t*, size_t)`; a null handler pauses receiving                                                                                                                             |
| `void SetEventHandler(EventHandler handler)`                 | `void(Stream&, const StreamEvent&)`                                                                                                                                                                  |
| `StreamStatistics GetStatistics() const`                     | Per-stream counters                                                                                                                                                                                  |
| `bool SetPriority(uint16_t)`, `uint16_t GetPriority() const` | Send priority, 0 (lowest) to 0xFFFF; MsQuic sends queued data of higher-priority streams first, equal ones round-robin. Ordering only, not a bandwidth guarantee. `SetPriority` is false once closed |

**Byte streams.** A stream has no message boundaries and chunk boundaries are arbitrary:
one `Send` can arrive as many chunks and many sends as one. Frame messages yourself,
for example with a length prefix:

```cpp
void SendMessage(libwt::Stream &stream, const std::string &payload)
{
    std::string frame(4, '\0');
    for (int i = 0; i < 4; ++i)
        frame[i] = static_cast<char>(payload.size() >> (24 - 8 * i)); // Big-endian length.
    frame += payload;
    stream.Send(frame.data(), frame.size()); // One call keeps the frame contiguous.
}

// In the data handler: append, then pop every complete message.
buffer.append(reinterpret_cast<const char *>(data), size);
while (buffer.size() >= 4)
{
    const auto b = reinterpret_cast<const uint8_t *>(buffer.data());
    const size_t length = (size_t{b[0]} << 24) | (size_t{b[1]} << 16) | (size_t{b[2]} << 8) | b[3];
    if (buffer.size() < 4 + length)
        break;
    handle(buffer.substr(4, length));
    buffer.erase(0, 4 + length);
}
```

Validate `length` against an application limit before buffering.

**Send results.** `SendResult` has the stream meanings:
`Accepted` (queued, not acknowledged), `TooLarge` (larger than the whole send queue),
`QueueFull` (exceeds the remaining queue space now), `Closed` (stream or session closed,
finished, reset, receive-only, or stopped by the peer), `Error` (invalid pointer or
transport/allocation failure).

**Backpressure.** The send queue holds bytes accepted by `Send` and not yet completed by
MsQuic, bounded by `stream_send_queue_bytes`. After a `QueueFull` rejection the `Drained`
event fires once, when the queue falls to half the limit; retry then. MsQuic stream flow
control applies underneath. Receiving is also flow controlled: with a null data handler
(or none set) the peer is held back, and setting a handler resumes delivery.

**Events.** `StreamEvent::type` is one of:

| `StreamEventType` | Meaning                                                       |
| ----------------- | ------------------------------------------------------------- |
| `Drained`         | Send queue fell to half its limit after a `Queue` rejection   |
| `Finished`        | Peer sent FIN; all earlier bytes were delivered               |
| `Reset`           | Peer reset its send side; no more data arrives                |
| `StopSending`     | Peer sent STOP_SENDING; the library reset the local send side |
| `Closed`          | Final event; handlers are released afterwards                 |

Events before an event handler is set are not replayed, so set it inside the stream
handler (or right after opening). A server-opened stream rejected by the peer's stream
limit is reported later as `Closed` without data.

**Error codes.** Application codes are `uint32_t` WebTransport codes, mapped to HTTP/3
codes `0x52e4a40fa8db + n + n/0x1e`. `StreamEvent::error_code` is set for `Reset` and
`StopSending` when the peer's code maps, and empty otherwise.

#### Session end

`on_close` receives a `SessionCloseInfo` with the first cause that ended the session
(a later one never replaces it):

| `cause`           | Meaning                                                       | `code` / `reason`                           | `transport_error`   |
| ----------------- | ------------------------------------------------------------- | ------------------------------------------- | ------------------- |
| `LocalClose`      | `Session::Close()` on this side                               | As passed                                   |                     |
| `PeerClose`       | CLOSE_WEBTRANSPORT_SESSION capsule from the peer              | From the capsule                            |                     |
| `PeerStreamEnded` | Peer ended the CONNECT stream without a capsule               | 0 / empty                                   |                     |
| `IdleTimeout`     | `idle_timeout_ms` elapsed                                     | 0 / empty                                   |                     |
| `ConnectionLost`  | Transport failure or the peer closed the QUIC connection      | 0 / empty                                   | QUIC status or code |
| `ProtocolError`   | HTTP/3 or WebTransport violation detected locally             | 0 / empty                                   | HTTP/3 error code   |
| `EndpointStopped` | `Server::Stop()` / `Client::Close()`, or `Shutdown()` timeout | 0 / empty (`Shutdown`: its code and reason) |                     |

`Close(code, reason)` sends the capsule (type `0x2843`, 4-byte big-endian code, UTF-8 reason)
in a DATA frame on the CONNECT stream with FIN; browsers report it as `closeCode`/`reason`
in `WebTransport.closed`. A reason over 1024 bytes is cut at a UTF-8 boundary, and invalid
UTF-8 is cut to its valid prefix with a warning. From that call the session is closed for
the application (`SendDatagram` and `Send` return `Closed`, opening streams returns `nullptr`).
`on_close` runs when the peer finishes the CONNECT stream, after which the QUIC connection is
closed with `H3_NO_ERROR`; if no FIN arrives, after `close_timeout_ms` of silence from the
peer. That timeout is the connection idle timeout, restarted by every received packet, and
the connection then ends without a CONNECTION_CLOSE frame. A received capsule is decoded the
same way; a reason that is not valid UTF-8 is cut to its valid prefix. Only the first
`Close()` has an effect.

**Lifecycle.** Session end (`Close()`, a CLOSE capsule, connection loss, or `Server::Stop()`)
resets every stream with `WEBTRANSPORT_SESSION_GONE` (`0x170d7b68`) and delivers each
stream's `Closed` event before the session's `on_close`. Stream handles are shared and
the library holds each stream until `Closed`, so dropping a handle early is safe and does
not close the stream. After `Closed`, operations return `State`, and handlers are
released, which breaks capture cycles. Rejected incoming streams (no handler, over the limit) and streams for an unknown
session are reset with `H3_REQUEST_REJECTED` and `WEBTRANSPORT_SESSION_GONE`.

## Callbacks and threading

- Serialize `Start()`, `Stop()`, destruction, and certificate rotation in the application. The same applies to `Client::Connect()`, `Close()`, and destruction.
- Transport callbacks are serialized per connection, but different connections can
  invoke callbacks concurrently. Protect shared application state.
- Logging can also occur synchronously from lifecycle operations; make the logger safe
  for calls from the application thread and transport threads.
- Do not call `Stop()` or destroy the server from a native callback: it waits for callbacks
  to complete. Signal an application thread to stop instead; `Client::Close()` follows the same rule.
- Callback state must outlive `Stop()` or the server destructor. Declare captured
  state before the server, or explicitly stop before destroying that state.
- Datagram and stream operations are thread-safe and nonblocking. Stream handlers run on
  MsQuic threads, serialized per connection, and must not block; stream data is borrowed
  for the callback only.
- Datagram sends are thread-safe and nonblocking. Avoid lengthy work in receive callbacks.
- Replacing a handler does not cancel an invocation already in progress.
- Avoid capturing the same owning `SessionPtr` in its own datagram handler; use the
  provided `Session&` or a weak pointer when ownership is unnecessary.

Exceptions from `on_request` reject admission. Exceptions from `on_session` or a
datagram, stream, or stream data/event handler cause connection shutdown. Exceptions from `on_close` and `on_log`
are contained. Callback failures increment the relevant error counters; a failing
logger is not recursively logged.

## Statistics

All integer fields are `uint64_t` except the narrower fields declared in
`TransportStatistics`. `EndpointStatistics` is shared by `Server` and `Client`. For a client, `connections_*`
describe its single outgoing connection: `connections_accepted` and `connections_rejected`
stay 0 (they count incoming connections), `connections_connected` counts completed
handshakes, `connections_closed` ended connections, and `active_connections` is 0 or 1.
Snapshots are race-free but not atomic across fields: concurrent activity can
make related counters temporarily differ.

### Server counters

| Fields                                                                         | Meaning                                                                                                  |
| ------------------------------------------------------------------------------ | -------------------------------------------------------------------------------------------------------- |
| `connections_accepted`, `connections_rejected`                                 | Connections admitted to tracking or refused at the listener limit/shutdown check (always 0 for a client) |
| `connections_connected`, `connections_closed`                                  | Completed handshakes and completed connection shutdowns                                                  |
| `active_connections`                                                           | Currently tracked connections, including handshakes and shutdowns                                        |
| `sessions_accepted`, `sessions_rejected`, `sessions_closed`, `active_sessions` | Session admission, rejection, close totals and current gauge                                             |
| `datagrams_ignored`                                                            | Incoming datagrams with an invalid identifier or no matching active session                              |
| `protocol_errors`                                                              | Locally initiated connection shutdowns with a non-normal HTTP/3 error code                               |
| `certificate_reloads`, `certificate_reload_errors`                             | Successful and failed rotation attempts                                                                  |

An accepted session is counted before the HTTP 200 send is attempted. Therefore
`sessions_accepted` can include a session that could not be published to a callback.
`protocol_errors` can also reflect callback/internal failures that close the connection.

### Datagram counters shared by server and session snapshots

| Fields                                                                                       | Meaning                                                                         |
| -------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------- |
| `datagrams_received`, `bytes_received`                                                       | Valid session datagrams received, even when no application handler is installed |
| `datagrams_sent`, `bytes_sent`                                                               | Sends accepted for processing, with application payload bytes only              |
| `send_rejected_too_large`, `send_rejected_queue_full`, `send_rejected_closed`, `send_errors` | Immediate send outcomes                                                         |
| `datagrams_acknowledged`                                                                     | Final acknowledged outcomes, including spurious acknowledgments                 |
| `datagrams_lost`                                                                             | Final lost/discarded outcomes                                                   |
| `datagrams_canceled`                                                                         | Final canceled outcomes                                                         |
| `callback_errors`                                                                            | Contained application callback exceptions                                       |

Totals are monotonic for the server object's lifetime or the individual session.
Only `active_*` fields are gauges. Pending send outcomes may update session totals
after its close callback. An acknowledgment describes transport receipt, not
application processing. Application byte counters exclude HTTP/3 and QUIC overhead.

### Stream counters

`EndpointStatistics` and `SessionStatistics` also contain the fields below; they
aggregate every stream of the server or session.

| Fields                                                                                                                   | Meaning                                                                 |
| ------------------------------------------------------------------------------------------------------------------------ | ----------------------------------------------------------------------- |
| `streams_opened`, `streams_accepted`, `streams_rejected`, `streams_closed`                                               | Server-opened, client-opened delivered to the handler, rejected, closed |
| `active_streams`                                                                                                         | Gauge of open streams                                                   |
| `stream_bytes_received`, `stream_chunks_received`                                                                        | Received payload bytes and data-handler chunks                          |
| `stream_bytes_sent`, `stream_sends`                                                                                      | Bytes and `Send` calls accepted                                         |
| `stream_send_rejected_too_large`, `stream_send_rejected_queue_full`, `stream_send_rejected_closed`, `stream_send_errors` | Immediate send outcomes                                                 |
| `stream_queued_bytes`                                                                                                    | Gauge: accepted, not yet completed by MsQuic                            |

`StreamStatistics` (from `Stream::GetStatistics()`) holds the per-stream equivalents
without the `stream_` prefix (`bytes_received`, `chunks_received`, `bytes_sent`, `sends`,
`send_rejected_*`, `send_errors`, `queued_bytes`) plus `callback_errors`.

### Live transport sample

Check `available` before using any other field. Samples are not cached as final
connection statistics after shutdown.

- Timing: `rtt_us`, `min_rtt_us`, `max_rtt_us` (microseconds).
- Capacity: `congestion_window_bytes`, `path_mtu` (bytes).
- Packets: `packets_sent`, `packets_received`, `suspected_lost_packets`, `spurious_lost_packets`.
- Transport bytes: `udp_bytes_sent`, `udp_bytes_received` (MsQuic totals).
- Receive failures: `receive_dropped_packets`, `receive_decryption_failures`.
