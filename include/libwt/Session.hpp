#pragma once

#include <libwt/Statistics.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace libwt
{
struct ServerTestAccess;
class Session;
class Stream;
namespace detail
{
struct Endpoint;
}
using SessionPtr = std::shared_ptr<Session>;
using StreamPtr = std::shared_ptr<Stream>;
enum class SendResult
{
    Accepted,
    TooLarge,
    QueueFull,
    Closed,
    Error
};
// Result of Session::SendDatagram, Stream::Send and Stream::Finish. Accepted is not an ACK.
// TooLarge: a datagram above MaxDatagramSize, or a stream send larger than the whole stream
// send queue. QueueFull: would exceed the queue now (for streams, wait for
// StreamEventType::Drained). Closed: session or stream closed, finished, reset, receive-only
// or stopped by the peer. Error: transport failure.

enum class StreamEventType
{
    Drained,     // Send queue fell to half its limit after a QueueFull rejection.
    Finished,    // Peer sent FIN; every byte before it was delivered to the data handler.
    Reset,       // Peer reset its send side (RESET_STREAM); no more data will arrive.
    StopSending, // Peer sent STOP_SENDING; the library reset the local send side.
    Closed       // Final event; handlers are released afterwards.
};

struct StreamEvent
{
    StreamEventType type;
    // WebTransport application error code for Reset/StopSending, when the peer's
    // HTTP/3 code maps to one (drafts 02, 07 and 14 use the same mapping).
    std::optional<uint32_t> error_code;
};

// WebTransport over HTTP/3 draft negotiated for a session: the newest one the peer
// advertised in SETTINGS. Chrome, Edge and Firefox speak draft-02, Safari drafts 07-14.
enum class ProtocolVersion
{
    Draft02, // SETTINGS_ENABLE_WEBTRANSPORT (0x2b603742)
    Draft07, // SETTINGS_WEBTRANSPORT_MAX_SESSIONS (0xc671706a)
    Draft14  // SETTINGS_WT_MAX_SESSIONS (0x14e9cd29)
};

enum class SessionCloseCause
{
    LocalClose,      // Session::Close() on this side.
    PeerClose,       // CLOSE_WEBTRANSPORT_SESSION capsule from the peer.
    PeerStreamEnded, // Peer ended the CONNECT stream without a capsule (code 0, empty reason).
    IdleTimeout,     // idle_timeout_ms elapsed.
    ConnectionLost,  // Transport failure or the peer closed the QUIC connection.
    ProtocolError,   // HTTP/3 or WebTransport violation detected locally.
    EndpointStopped  // Server::Stop() / Client::Close().
};

struct SessionCloseInfo
{
    SessionCloseCause cause = SessionCloseCause::ConnectionLost;
    uint32_t code = 0;  // WebTransport application code (LocalClose, PeerClose).
    std::string reason; // UTF-8, at most 1024 bytes.
    // HTTP/3 error code or QUIC_STATUS when the transport or a protocol error ended it.
    std::optional<uint64_t> transport_error;
};

struct Request
{
    std::string authority;
    std::string path;
    std::string origin;
    std::string peer_address;
    uint16_t peer_port = 0;
};

// Threshold in EndpointConfig::log_level: records at this level or more severe are delivered.
enum class LogLevel
{
    Error,
    Warning,
    Info,
    Debug
};

struct LogRecord
{
    LogLevel level;
    std::string message;
    std::optional<uint64_t> session_id;
};

// Settings shared by Server and Client.
struct EndpointConfig
{
    uint32_t idle_timeout_ms = 30000;
    uint32_t handshake_timeout_ms = 5000;
    // Concurrent peer-opened WebTransport streams per session. The QUIC stream
    // limit advertised to the peer is derived from these; any excess is reset with
    // H3_REQUEST_REJECTED. Zero disables that kind of incoming stream.
    uint16_t max_incoming_bidirectional_streams = 16;
    uint16_t max_incoming_unidirectional_streams = 16;
    // After Session::Close sends the CLOSE capsule and FIN, how long to wait for the peer's
    // FIN. Implemented as the connection idle timeout, so it counts from the last packet
    // received and the connection then ends silently (no CONNECTION_CLOSE). When the peer's
    // FIN arrives first, the connection is closed with H3_NO_ERROR. Zero is treated as 1.
    uint32_t close_timeout_ms = 1000;
    // Per-stream bound on bytes accepted by Stream::Send and not yet completed by MsQuic.
    size_t stream_send_queue_bytes = 256 * 1024;
    // Send priority given to every new stream, local or peer-opened (see Stream::SetPriority).
    uint16_t default_stream_priority = 0x7FFF;

    // Callbacks are serialized per connection, but different connections may run
    // concurrently. Do not stop/destruct the owning Server or Client from a callback.
    // Server: called after HTTP 200 is queued. Client: called after HTTP 200 arrives.
    std::function<void(const SessionPtr &)> on_session;
    // Called once per session, with the first cause that ended it.
    std::function<void(const SessionPtr &, const SessionCloseInfo &)> on_close;
    std::function<void(const LogRecord &)> on_log;
    // Records less severe than this are dropped before their message is built.
    LogLevel log_level = LogLevel::Warning;
};

// A WebTransport stream: an ordered, reliable byte stream with no message
// boundaries (framing is the application's business). Handles are shared; the
// library keeps the stream alive until its Closed event, whether or not the
// application still holds a handle. Methods are thread-safe and nonblocking;
// handlers run on MsQuic threads, serialized per connection, and must not block.
class Stream
{
  public:
    // Data is borrowed for the duration of the callback; chunks arrive in order but
    // chunk boundaries are arbitrary. Without a data handler receiving is paused and
    // the peer is held back by QUIC flow control; setting one resumes delivery.
    using DataHandler = std::function<void(Stream &, const uint8_t *, size_t)>;
    using EventHandler = std::function<void(Stream &, const StreamEvent &)>;
    ~Stream();
    // QUIC stream ID. UINT64_MAX for a server-opened stream until MsQuic starts it.
    uint64_t Id() const;
    uint64_t SessionId() const;
    bool IsBidirectional() const;
    bool IsLocal() const; // Opened by this side (server or client).
    // Copies and queues data; Accepted is not an acknowledgement. fin=true finishes
    // the send side after the data. Send on a peer-opened unidirectional stream fails.
    SendResult Send(const void *data, size_t size, bool fin = false);
    SendResult Finish();
    // Abruptly ends the send side (RESET_STREAM) / asks the peer to stop (STOP_SENDING).
    void Reset(uint32_t error_code = 0);
    void StopSending(uint32_t error_code = 0);
    // Replacing a handler does not cancel a callback already in progress. Events that
    // occur before an event handler is set are not replayed; set it promptly (for
    // incoming streams, inside the stream handler).
    void SetDataHandler(DataHandler handler);
    void SetEventHandler(EventHandler handler);
    StreamStatistics GetStatistics() const;
    // Send priority: when several streams of a connection have data queued, MsQuic sends the
    // higher value first (0 lowest, 0xFFFF highest, EndpointConfig::default_stream_priority
    // initially); streams of equal priority share the connection round-robin. It only orders
    // sending, so it is a strong preference, not a bandwidth guarantee. False once closed.
    bool SetPriority(uint16_t priority);
    uint16_t GetPriority() const;

    Stream(const Stream &) = delete;
    Stream &operator=(const Stream &) = delete;

  private:
    struct Impl;
    explicit Stream(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
    friend class Server;
    friend class Client;
    friend struct detail::Endpoint;
};

class Session
{
  public:
    using DatagramHandler = std::function<void(Session &, const uint8_t *, size_t)>;
    // Called for each accepted peer-opened stream, before any of its data or events.
    using StreamHandler = std::function<void(Session &, const StreamPtr &)>;
    // Called once when the peer asks to end the session (DRAIN_WEBTRANSPORT_SESSION or
    // HTTP/3 GOAWAY); the session stays usable until it is closed.
    using DrainHandler = std::function<void(Session &)>;
    ~Session();
    // Thread-safe, nonblocking. The library copies the payload. Accepted means queued,
    // not acknowledged; otherwise the result is the reason for the immediate rejection.
    SendResult SendDatagram(const void *data, size_t size);
    // Largest size SendDatagram accepts now; 0 when datagrams are unavailable or the
    // session is closed. Thread-safe; may change during the session (PMTU, datagram state).
    size_t MaxDatagramSize() const;
    // Sends CLOSE_WEBTRANSPORT_SESSION and FIN; the session is closed for the application at
    // once and on_close runs when the peer finishes the CONNECT stream or close_timeout_ms
    // passes. reason is cut to 1024 bytes at a UTF-8 boundary.
    void Close(uint32_t code = 0, std::string_view reason = {});
    // Sends DRAIN_WEBTRANSPORT_SESSION: asks the peer to end the session. Thread-safe.
    void Drain();
    // True once the peer asked to end the session. Replacing the handler does not cancel
    // a callback already in progress.
    bool IsDraining() const;
    void SetDrainHandler(DrainHandler handler);
    // nullopt until on_close is called. Thread-safe.
    std::optional<SessionCloseInfo> GetCloseInfo() const;
    uint64_t Id() const;
    TransportStatistics GetTransportStatistics() const;
    SessionStatistics GetStatistics() const;
    // Replacing a handler does not cancel a callback already in progress.
    // Data is borrowed only for the duration of the callback.
    void SetDatagramHandler(DatagramHandler handler);
    const Request &GetRequest() const;
    ProtocolVersion GetProtocolVersion() const;
    // Without a stream handler, peer-opened streams are rejected (counted in
    // streams_rejected). Set it in on_session so no stream is missed.
    void SetStreamHandler(StreamHandler handler);
    // Thread-safe, nonblocking. nullptr when the session is closed or MsQuic refuses;
    // the peer's stream limit is reported later as a Closed event without data.
    StreamPtr OpenBidirectionalStream();
    StreamPtr OpenUnidirectionalStream(); // Send-only.

    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

  private:
    struct Impl;
    explicit Session(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
    friend class Server;
    friend class Client;
    friend struct detail::Endpoint;
};
} // namespace libwt
