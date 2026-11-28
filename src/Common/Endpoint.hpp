#pragma once
#include <libwt/Session.hpp>
#include "Http3Utils.hpp"
#include "Statistics.hpp"
#include <msquic.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <utility>

namespace libwt
{
using namespace detail;

struct Session::Impl
{
    std::shared_ptr<detail::SessionCounters> counters = std::make_shared<detail::SessionCounters>();
    std::shared_ptr<detail::ServerCounters> total;
    uint64_t id = 0;
    Request request;
    ProtocolVersion version = ProtocolVersion::Draft02;
    std::mutex handler_mutex;
    Session::DatagramHandler datagram_handler;
    Session::DrainHandler drain_handler;
    bool draining = false; // Guarded by handler_mutex.
    bool closed = false;
    std::optional<SessionCloseInfo> close_info; // Guarded by handler_mutex.
    std::function<SendResult(const void *, size_t)> send;
    std::function<void(uint32_t, std::string)> close;
    std::function<void()> drain;
    std::function<TransportStatistics()> transport;
    std::function<size_t()> datagram_limit;
    std::function<StreamPtr(bool bidirectional)> open;
    Session::StreamHandler stream_handler;
};

struct Stream::Impl
{
    const QUIC_API_TABLE *api = nullptr;
    // Guards handle, send/receive state and handlers. Recursive because MsQuic may
    // run StreamSend completions inline on its worker thread.
    std::recursive_mutex mutex;
    HQUIC handle = nullptr; // Null once Closed; only then may MsQuic close it.
    std::atomic<uint64_t> id{UINT64_MAX};
    std::atomic<uint16_t> priority{0x7FFF}; // As last set; MsQuic's own default is 0x7FFF.
    // SetPriority calls using handle outside the mutex; Release then leaves StreamClose to
    // the last of them (close_deferred).
    unsigned handle_users = 0;
    bool close_deferred = false;
    uint64_t session_id = 0;
    bool bidirectional = false;
    bool local = false;
    bool send_open = false;
    bool receive_paused = false;
    bool blocked = false;
    std::atomic<bool> closed{false};
    size_t queue_limit = 0;
    Stream::DataHandler data_handler;
    Stream::EventHandler event_handler;
    detail::StreamCounters counters;
    std::shared_ptr<detail::SessionCounters> session;
    std::shared_ptr<detail::ServerCounters> total;

    template <typename F> void Traffic(F f)
    {
        f(static_cast<detail::StreamTrafficCounters &>(counters));
        f(session->traffic);
        f(total->traffic);
    }
    template <typename F> void Totals(F f)
    {
        f(static_cast<detail::StreamTotals &>(*session));
        f(static_cast<detail::StreamTotals &>(*total));
    }
};

// State and HTTP/3 handling shared by Server::Impl and Client::Impl. A Connection runs
// either role; the role-specific steps (CONNECT admission, CONNECT request/response)
// live in src/Server and src/Client.
namespace detail
{
struct Endpoint
{
    struct Connection;
    struct Stream
    {
        Connection *connection = nullptr;
        HQUIC handle = nullptr;
        uint64_t id = 0;
        uint64_t kind = UINT64_MAX;
        bool local = false;
        bool headers_seen = false;
        bool pending_connect = false;
        bool session_stream = false;
        bool finished = false;
        std::atomic<bool> fin_sent{false}; // CONNECT stream: our FIN is already queued.
        StreamPtr app; // Set once this is an accepted or opened WebTransport stream.
        Bytes input;
        Bytes capsules;
        ConnectHeaders headers;
    };

    struct SendBuffer
    {
        Bytes bytes;
        QUIC_BUFFER buffer;
        std::shared_ptr<detail::SessionCounters> session_counters;
        std::shared_ptr<libwt::Stream::Impl> stream; // WebTransport stream sends.
        size_t app_bytes = 0;
        explicit SendBuffer(Bytes data, std::shared_ptr<detail::SessionCounters> counters = {})
            : bytes(std::move(data)), buffer{static_cast<uint32_t>(bytes.size()), bytes.data()},
              session_counters(std::move(counters))
        {
        }
    };

    struct Connection : std::enable_shared_from_this<Connection>
    {
        Endpoint &owner;
        HQUIC handle;
        std::mutex send_mutex;
        bool closing = false;
        std::atomic<bool> connected{false}; // Handshake done; until then shutdown is silent.
        bool session_active = false;
        bool session_used = false;
        std::atomic<bool> going_away{false}; // Server: GOAWAY sent; new CONNECTs are rejected.
        bool settings_received = false;
        unsigned critical_streams = 0;
        PeerSettings peer_settings;
        // MsQuic 2.4 can negotiate this before assigning the application callback.
        // Until a size event arrives, DatagramSend itself enforces the peer/MTU limit.
        std::atomic<uint16_t> max_datagram{UINT16_MAX};
        std::atomic<unsigned> pending_sends{0};
        std::mutex streams_mutex; // Guards the map only; never held across callbacks.
        std::unordered_map<HQUIC, std::shared_ptr<Stream>> streams;
        SessionPtr session;
        bool session_published = false;
        uint64_t session_stream_id = 0;
        Request request;
        const bool client;
        std::optional<SessionCloseInfo> close_info; // First cause wins; guarded by send_mutex.
        std::string failure; // Client: why the connection ended without a session.
        std::string authority, path, origin; // Client: the CONNECT request to send.
        Connection(Endpoint &endpoint, HQUIC quic, bool is_client = false)
            : owner(endpoint), handle(quic), client(is_client)
        {
        }

        void Cause(SessionCloseCause cause, uint32_t code = 0, std::string reason = {},
                   std::optional<uint64_t> error = {}) // Caller holds send_mutex.
        {
            if (!close_info)
                close_info = SessionCloseInfo{cause, code, std::move(reason), error};
        }
        bool ShutdownLocked(uint64_t error);
        void Shutdown(uint64_t error);
        void CloseSession(uint64_t id, uint32_t code, std::string reason);
        void DrainSession(uint64_t id);                          // Sends the DRAIN capsule.
        void GoAway();                                           // GOAWAY, then DrainSession.
        void EndSession(uint32_t code, std::string reason);      // Shutdown timeout: Close.
        void PeerDrain();                                        // DRAIN or GOAWAY arrived.
        TransportStatistics GetTransportStatistics(uint64_t id);
        // Largest datagram payload session id can send now; nullopt when it cannot
        // send datagrams at all. Caller holds send_mutex.
        std::optional<size_t> DatagramLimitLocked(uint64_t id) const;
        SendResult SendDatagram(uint64_t id, const void *data, size_t size,
                                    const std::shared_ptr<detail::SessionCounters> &counters);
        bool Send(Stream &stream, Bytes bytes, QUIC_SEND_FLAGS flags = QUIC_SEND_FLAG_NONE);
        // Records cause unless an earlier one exists, then ends the session (on_close).
        void FinishSession(std::optional<SessionCloseInfo> cause = {});
        std::vector<std::shared_ptr<Stream>> StreamSnapshot();
        void Track(const std::shared_ptr<Stream> &stream);
        StreamPtr NewAppStream(const SessionPtr &owner_session, bool bidirectional, bool local);
        StreamPtr OpenStream(uint64_t id, bool bidirectional);
        void AcceptStream(Stream &stream, uint64_t session_id, size_t header_bytes);
        void CloseAppStream(Stream &stream);
        QUIC_STATUS OnAppStream(Stream &stream, QUIC_STREAM_EVENT &event);
        void Release(Stream &stream);
        void Emit(const StreamPtr &app, StreamEvent event);
        bool StartControl();
        void Reject(Stream &stream, unsigned status);
        SessionPtr NewSession(Request request);
        bool Activate(Stream &stream, const SessionPtr &opened);
        void Publish(const SessionPtr &opened);
        void TryOpen(Stream &stream);         // Server: admission of a CONNECT request.
        bool SendConnect();                   // Client: opens the CONNECT stream.
        void OnResponse(Stream &stream);      // Client: the CONNECT response.
        QUIC_STATUS OnCertificate(QUIC_CONNECTION_EVENT &event); // Client.
        void Fail(std::string reason);        // Client: record a failure and shut down.
        bool Capsules(Stream &stream, const uint8_t *data, size_t size);
        void Process(Stream &stream);
        QUIC_STATUS OnStream(Stream &stream, QUIC_STREAM_EVENT &event);
        static QUIC_STATUS QUIC_API StreamCallback(HQUIC, void *context, QUIC_STREAM_EVENT *event);
        QUIC_STATUS OnEvent(QUIC_CONNECTION_EVENT &event);
        static QUIC_STATUS QUIC_API Callback(HQUIC, void *context, QUIC_CONNECTION_EVENT *event);
    };

    std::shared_ptr<detail::ServerCounters> counters = std::make_shared<detail::ServerCounters>();
    const QUIC_API_TABLE *api = nullptr;
    HQUIC registration = nullptr;
    HQUIC configuration = nullptr;
    std::mutex configuration_mutex;
    std::mutex connections_mutex;
    std::condition_variable connections_changed;
    std::unordered_map<HQUIC, std::shared_ptr<Connection>> connections;
    std::atomic<uint64_t> next_session{0};

    virtual ~Endpoint() = default;
    virtual const EndpointConfig &Config() const = 0;
    // Server: the on_request admission callback. Client: unused.
    virtual bool Admit(const Request &) { return false; }
    // Client: verify_certificate, or false without one.
    virtual bool VerifyCertificate(const uint8_t *, size_t) { return false; }
    // Client: the connection ended without publishing a session.
    virtual void OnFailure(const std::string &) {}

    void Log(LogLevel level, std::string_view message, std::optional<uint64_t> session_id = {},
             std::optional<uint64_t> error_code = {}) noexcept;
    // MsQuic settings common to both roles; peer stream limits derive from Config().
    QUIC_SETTINGS Settings() const;
    // MsQuicOpen2 + RegistrationOpen.
    bool Open(std::string &error);
    std::vector<std::shared_ptr<Connection>> Snapshot();
    // Shuts down every connection and waits for their callbacks.
    void Drain();
    // Drain, then closes configuration, registration and API (Server; a Client shares them).
    void Close();
};
} // namespace detail
} // namespace libwt
