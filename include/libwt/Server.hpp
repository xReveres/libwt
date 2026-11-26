#pragma once

#include <libwt/Statistics.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace libwt
{
struct ServerTestAccess;
class Session;
class Stream;
using SessionPtr = std::shared_ptr<Session>;
using StreamPtr = std::shared_ptr<Stream>;
enum class DatagramResult
{
    Accepted,
    Size,
    Queue,
    State,
    Error
};
// Stream sends reuse the datagram reasons: Size = larger than the whole stream send
// queue, Queue = would exceed it now (wait for StreamEventType::Drained), State =
// stream/session closed, finished, reset, receive-only or stopped by the peer.
using StreamSendResult = DatagramResult;

enum class StreamEventType
{
    Drained,     // Send queue fell to half its limit after a Queue rejection.
    Finished,    // Peer sent FIN; every byte before it was delivered to the data handler.
    Reset,       // Peer reset its send side (RESET_STREAM); no more data will arrive.
    StopSending, // Peer sent STOP_SENDING; the library reset the local send side.
    Closed       // Final event; handlers are released afterwards.
};

struct StreamEvent
{
    StreamEventType type;
    // WebTransport application error code for Reset/StopSending, when the peer's
    // HTTP/3 code maps to one (draft-02 and draft-07 use the same mapping).
    std::optional<uint32_t> error_code;
};

struct Request
{
    std::string authority;
    std::string path;
    std::string origin;
    std::string peer_address;
    uint16_t peer_port = 0;
};

enum class LogLevel
{
    Warning,
    Error
};

struct LogRecord
{
    LogLevel level;
    std::string message;
    std::optional<uint64_t> session_id;
};

struct ServerConfig
{
    std::string bind_address = "127.0.0.1";
    uint16_t port = 4433;
    std::string certificate_file;
    std::string private_key_file;
    uint32_t idle_timeout_ms = 30000;
    uint32_t handshake_timeout_ms = 5000;
    size_t max_connections = 1024;
    // Concurrent client-opened WebTransport streams per session. The QUIC stream
    // limit advertised to the peer is derived from these; any excess is reset with
    // H3_REQUEST_REJECTED. Zero disables that kind of incoming stream.
    uint16_t max_incoming_bidirectional_streams = 16;
    uint16_t max_incoming_unidirectional_streams = 16;
    // Per-stream bound on bytes accepted by Stream::Send and not yet completed by MsQuic.
    size_t stream_send_queue_bytes = 256 * 1024;

    // Callbacks are serialized per connection, but different connections may run
    // concurrently. Do not call Server::Stop/destruct the server from a callback.
    // Return false to reject CONNECT with HTTP 403. No Session is exposed yet.
    std::function<bool(const Request &)> on_request;
    // Called after HTTP 200 is queued and sending is enabled.
    std::function<void(const SessionPtr &)> on_session;
    std::function<void(const SessionPtr &)> on_close;
    std::function<void(const LogRecord &)> on_log;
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
    bool IsLocal() const; // Opened by the server.
    // Copies and queues data; Accepted is not an acknowledgement. fin=true finishes
    // the send side after the data. Send-only on unidirectional client streams fails.
    StreamSendResult Send(const void *data, size_t size, bool fin = false);
    StreamSendResult Finish();
    // Abruptly ends the send side (RESET_STREAM) / asks the peer to stop (STOP_SENDING).
    void Reset(uint32_t error_code = 0);
    void StopSending(uint32_t error_code = 0);
    // Replacing a handler does not cancel a callback already in progress. Events that
    // occur before an event handler is set are not replayed; set it promptly (for
    // incoming streams, inside the stream handler).
    void SetDataHandler(DataHandler handler);
    void SetEventHandler(EventHandler handler);
    StreamStatistics GetStatistics() const;

    Stream(const Stream &) = delete;
    Stream &operator=(const Stream &) = delete;

  private:
    struct Impl;
    explicit Stream(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
    friend class Server;
};

class Session
{
  public:
    using DatagramHandler = std::function<void(Session &, const uint8_t *, size_t)>;
    // Called for each accepted client-opened stream, before any of its data or events.
    using StreamHandler = std::function<void(Session &, const StreamPtr &)>;
    ~Session();
    // Thread-safe, nonblocking. False means closed, too large, or queue full.
    // True means queued, not acknowledged. The library copies the payload.
    bool SendDatagram(const void *data, size_t size);
    // Same operation with a reason for immediate rejection. Accepted is not an ACK.
    DatagramResult TrySendDatagram(const void *data, size_t size);
    void Close();
    uint64_t Id() const;
    TransportStatistics GetTransportStatistics() const;
    SessionStatistics GetStatistics() const;
    // Replacing a handler does not cancel a callback already in progress.
    // Data is borrowed only for the duration of the callback.
    void SetDatagramHandler(DatagramHandler handler);
    const Request &GetRequest() const;
    // Without a stream handler, client-opened streams are rejected (counted in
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
};

class Server
{
  public:
    explicit Server(ServerConfig config);
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // Lifecycle calls must be serialized by the application. Stop waits for all
    // callbacks; application callback state must outlive Stop/the destructor.
    bool Start(std::string &error);
    void Stop();
    ServerStatistics GetStatistics() const;
    // Transactional TLS rotation for new connections; live sessions stay open.
    bool ReloadCertificate(const std::string &certificate_file, const std::string &private_key_file,
                           std::string &error);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend struct ServerTestAccess;
    friend class Stream;
};
} // namespace libwt
