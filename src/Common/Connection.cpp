#include "Endpoint.hpp"
#include <algorithm>
#include <cstring>

namespace libwt
{
using namespace detail;

Session::Session(std::shared_ptr<Impl> impl) : impl_(std::move(impl))
{
}
Session::~Session() = default;
uint64_t Session::Id() const
{
    return impl_->id;
}
SessionStatistics Session::GetStatistics() const
{
    return impl_->counters->Snapshot();
}
void Session::SetDatagramHandler(DatagramHandler handler)
{
    DatagramHandler previous;
    {
        std::lock_guard<std::mutex> lock(impl_->handler_mutex);
        if (!impl_->closed)
        {
            previous = std::move(impl_->datagram_handler);
            impl_->datagram_handler = std::move(handler);
        }
    }
}
void Session::SetDrainHandler(DrainHandler handler)
{
    DrainHandler previous;
    std::lock_guard<std::mutex> lock(impl_->handler_mutex);
    if (!impl_->closed)
    {
        previous = std::move(impl_->drain_handler);
        impl_->drain_handler = std::move(handler);
    }
}
bool Session::IsDraining() const
{
    std::lock_guard<std::mutex> lock(impl_->handler_mutex);
    return impl_->draining;
}
void Session::Drain()
{
    impl_->drain();
}
const Request &Session::GetRequest() const
{
    return impl_->request;
}
ProtocolVersion Session::GetProtocolVersion() const
{
    return impl_->version;
}
SendResult Session::SendDatagram(const void *data, size_t size)
{
    const auto result = impl_->send(data, size);
    impl_->counters->RecordSend(result, size);
    impl_->total->RecordSend(result, size);
    return result;
}
size_t Session::MaxDatagramSize() const
{
    return impl_->datagram_limit();
}
TransportStatistics Session::GetTransportStatistics() const
{
    return impl_->transport();
}
void Session::Close(uint32_t code, std::string_view reason)
{
    impl_->close(code, std::string(reason));
}
std::optional<SessionCloseInfo> Session::GetCloseInfo() const
{
    std::lock_guard<std::mutex> lock(impl_->handler_mutex);
    return impl_->close_info;
}

bool detail::Endpoint::Connection::ShutdownLocked(uint64_t error)
{
    if (handle && !closing)
    {
        closing = true;
        if (error != H3NoError)
        {
            ++owner.counters->protocol_errors;
            Cause(SessionCloseCause::ProtocolError, 0, {}, error);
        }
        owner.api->ConnectionShutdown(handle,
                                      connected ? QUIC_CONNECTION_SHUTDOWN_FLAG_NONE
                                                : QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT,
                                      error);
        return error != H3NoError;
    }
    return false;
}

void detail::Endpoint::Connection::Shutdown(uint64_t error)
{
    bool report = false;
    std::optional<uint64_t> session_id;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        report = ShutdownLocked(error);
        if (report && session)
            session_id = session->Id();
    }
    if (report)
        owner.Log(LogLevel::Error, "Connection closed with HTTP/3 error code", session_id, error);
}

void detail::Endpoint::Connection::CloseSession(uint64_t id, uint32_t code, std::string reason)
{
    if (const auto kept = Utf8Prefix(reason, MaxCloseReasonBytes); kept < reason.size())
    {
        if (kept == Utf8Prefix(reason))
            owner.Log(LogLevel::Warning, "close reason cut to 1024 bytes", id);
        else
            owner.Log(LogLevel::Warning, "close reason is not valid UTF-8; cut", id);
        reason.resize(kept);
    }
    std::shared_ptr<Stream> connect;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (!handle || closing || !session_active || !session || session->Id() != id)
            return;
        for (auto &candidate : StreamSnapshot())
            if (candidate->session_stream && candidate->handle)
                connect = candidate;
        if (!connect)
            return;
        // New sends, streams and datagrams fail from now on; FinishSession runs when the
        // peer ends the CONNECT stream. The idle timeout then bounds the wait for that FIN.
        session_active = false;
        Cause(SessionCloseCause::LocalClose, code, reason);
        QUIC_SETTINGS settings{};
        settings.IdleTimeoutMs = std::max(1u, owner.Config().close_timeout_ms);
        settings.IsSet.IdleTimeoutMs = TRUE;
        owner.api->SetParam(handle, QUIC_PARAM_CONN_SETTINGS, sizeof(settings), &settings);
        connect->fin_sent = true;
    }
    Send(*connect, CloseCapsule(code, reason), QUIC_SEND_FLAG_FIN);
}

void detail::Endpoint::Connection::DrainSession(uint64_t id)
{
    std::shared_ptr<Stream> connect;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (!handle || closing || !session_active || !session || session->Id() != id)
            return;
        for (auto &candidate : StreamSnapshot())
            if (candidate->session_stream && candidate->handle)
                connect = candidate;
    }
    if (connect)
        Send(*connect, DrainCapsule());
}

void detail::Endpoint::Connection::GoAway()
{
    std::shared_ptr<Stream> control;
    uint64_t next = 0, id = 0; // Stream ID of the first request we will not process.
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (!handle || closing || going_away.exchange(true))
            return;
        if (session_active && session)
            next = session_stream_id + 4, id = session->Id();
        for (auto &candidate : StreamSnapshot())
            if (candidate->kind == ControlStream && candidate->local && candidate->handle)
                control = candidate;
    }
    if (control)
        Send(*control, Goaway(next));
    if (id)
        DrainSession(id);
}

void detail::Endpoint::Connection::EndSession(uint32_t code, std::string reason)
{
    uint64_t id;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (!session)
            return;
        Cause(SessionCloseCause::EndpointStopped, code, reason);
        id = session->Id();
    }
    CloseSession(id, code, std::move(reason));
}

void detail::Endpoint::Connection::PeerDrain()
{
    SessionPtr current;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (session_active)
            current = session;
    }
    Session::DrainHandler handler;
    {
        if (!current)
            return;
        std::lock_guard<std::mutex> lock(current->impl_->handler_mutex);
        if (current->impl_->closed || std::exchange(current->impl_->draining, true))
            return;
        handler = current->impl_->drain_handler;
    }
    try
    {
        if (handler)
            handler(*current);
    }
    catch (...)
    {
        detail::RecordCallbackError(*owner.counters, *current->impl_->counters);
        owner.Log(LogLevel::Error, "drain handler threw", current->Id());
    }
}

TransportStatistics detail::Endpoint::Connection::GetTransportStatistics(uint64_t id)
{
    std::lock_guard<std::mutex> lock(send_mutex);
    TransportStatistics result;
    if (!handle || closing || !session_active || !session || session->Id() != id)
        return result;
    QUIC_STATISTICS_V2 stats{};
    uint32_t size = sizeof(stats);
    if (QUIC_FAILED(owner.api->GetParam(handle, QUIC_PARAM_CONN_STATISTICS_V2, &size, &stats)))
        return result;
    result.available = true;
    result.rtt_us = stats.Rtt;
    result.min_rtt_us = stats.MinRtt;
    result.max_rtt_us = stats.MaxRtt;
    result.congestion_window_bytes = stats.SendCongestionWindow;
    result.path_mtu = stats.SendPathMtu;
    result.packets_sent = stats.SendTotalPackets;
    result.packets_received = stats.RecvTotalPackets;
    result.suspected_lost_packets = stats.SendSuspectedLostPackets;
    result.spurious_lost_packets = stats.SendSpuriousLostPackets;
    result.udp_bytes_sent = stats.SendTotalBytes;
    result.udp_bytes_received = stats.RecvTotalBytes;
    result.receive_dropped_packets = stats.RecvDroppedPackets;
    result.receive_decryption_failures = stats.RecvDecryptionFailures;
    return result;
}

std::optional<size_t> detail::Endpoint::Connection::DatagramLimitLocked(uint64_t id) const
{
    const size_t maximum = max_datagram.load();
    if (!handle || closing || !session_active || !session || session->Id() != id || !maximum)
        return std::nullopt;
    const size_t header = VarIntSize(session_stream_id / 4);
    return std::min(maximum > header ? maximum - header : 0, MaxDatagramPayloadBytes);
}

SendResult
detail::Endpoint::Connection::SendDatagram(uint64_t id, const void *data, size_t size,
                                       const std::shared_ptr<detail::SessionCounters> &counters)
{
    if (!data && size)
        return SendResult::Error;
    std::lock_guard<std::mutex> lock(send_mutex);
    const auto limit = DatagramLimitLocked(id);
    if (!limit)
        return SendResult::Closed;
    if (size > *limit)
        return SendResult::TooLarge;
    if (pending_sends >= MaxPendingSends)
        return SendResult::QueueFull;
    try
    {
        Bytes bytes;
        WriteVarInt(bytes, session_stream_id / 4);
        if (size)
        {
            auto begin = static_cast<const uint8_t *>(data);
            bytes.insert(bytes.end(), begin, begin + size);
        }
        auto buffer = std::make_unique<SendBuffer>(std::move(bytes), counters);
        ++pending_sends;
        const auto status =
            owner.api->DatagramSend(handle, &buffer->buffer, 1, QUIC_SEND_FLAG_NONE, buffer.get());
        if (QUIC_FAILED(status))
        {
            --pending_sends;
            // Buffers/count/flags above are valid. MsQuic reports its
            // current datagram size limit as INVALID_PARAMETER, including
            // when DATAGRAM_STATE_CHANGED preceded callback installation.
            if (status == QUIC_STATUS_INVALID_PARAMETER)
                return SendResult::TooLarge;
            if (status == QUIC_STATUS_INVALID_STATE || status == QUIC_STATUS_ABORTED)
                return SendResult::Closed;
            if (status == QUIC_STATUS_OUT_OF_MEMORY)
                return SendResult::QueueFull;
            return SendResult::Error;
        }
        buffer.release();
        return SendResult::Accepted;
    }
    catch (...)
    {
        return SendResult::Error;
    }
}

bool detail::Endpoint::Connection::Send(Stream &stream, Bytes bytes, QUIC_SEND_FLAGS flags)
{
    if (pending_sends >= MaxPendingSends)
    {
        Shutdown(H3ExcessiveLoad);
        return false;
    }
    auto buffer = std::make_unique<SendBuffer>(std::move(bytes));
    ++pending_sends;
    const auto status =
        owner.api->StreamSend(stream.handle, &buffer->buffer, 1, flags, buffer.get());
    if (QUIC_FAILED(status))
    {
        --pending_sends;
        Shutdown(H3GeneralError);
        return false;
    }
    buffer.release();
    return true;
}

void detail::Endpoint::Connection::FinishSession(std::optional<SessionCloseInfo> cause)
{
    SessionPtr ended;
    bool published = false;
    SessionCloseInfo info;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (cause)
            Cause(cause->cause, cause->code, std::move(cause->reason), cause->transport_error);
        if (close_info)
            info = *close_info;
        session_active = false;
        ended = std::move(session);
        published = std::exchange(session_published, false);
    }
    if (ended)
    {
        Session::DatagramHandler previous;
        Session::StreamHandler previous_streams;
        Session::DrainHandler previous_drain;
        {
            std::lock_guard<std::mutex> lock(ended->impl_->handler_mutex);
            ended->impl_->closed = true;
            ended->impl_->close_info = info;
            previous = std::move(ended->impl_->datagram_handler);
            previous_streams = std::move(ended->impl_->stream_handler);
            previous_drain = std::move(ended->impl_->drain_handler);
        }
        for (auto &stream : StreamSnapshot())
            if (stream->app && stream->handle)
            {
                owner.api->StreamShutdown(stream->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT,
                                          WebTransportSessionGone);
                CloseAppStream(*stream);
            }
        ++owner.counters->sessions_closed;
        --owner.counters->active_sessions;
    }
    if (ended && published && owner.Config().on_close)
    {
        try
        {
            owner.Config().on_close(ended, info);
        }
        catch (...)
        {
            detail::RecordCallbackError(*owner.counters, *ended->impl_->counters);
            owner.Log(LogLevel::Error, "on_close callback threw", ended->Id());
        }
    }
    if (ended && info.cause == SessionCloseCause::LocalClose)
        Shutdown(H3NoError); // The CLOSE capsule has been answered (or the wait is over).
}

bool detail::Endpoint::Connection::StartControl()
{
    auto stream = std::make_shared<Stream>();
    stream->connection = this;
    stream->local = true;
    stream->kind = ControlStream;
    if (QUIC_FAILED(owner.api->StreamOpen(handle, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL,
                                          StreamCallback, stream.get(), &stream->handle)))
        return false;
    Track(stream);
    if (QUIC_FAILED(owner.api->StreamStart(stream->handle, QUIC_STREAM_START_FLAG_IMMEDIATE)))
        return false;
    return Send(*stream, detail::Settings(!client));
}

SessionPtr detail::Endpoint::Connection::NewSession(Request incoming)
{
    auto state = std::make_shared<Session::Impl>();
    state->id = ++owner.next_session;
    state->request = std::move(incoming);
    state->version = peer_settings.Newest();
    state->total = owner.counters;
    std::weak_ptr<Connection> weak = shared_from_this();
    const auto id = state->id;
    const auto session_counters = state->counters;
    state->send = [weak, id, session_counters](const void *data, size_t size)
    {
        auto connection = weak.lock();
        return connection ? connection->SendDatagram(id, data, size, session_counters)
                          : SendResult::Closed;
    };
    state->transport = [weak, id]
    {
        auto connection = weak.lock();
        return connection ? connection->GetTransportStatistics(id) : TransportStatistics{};
    };
    state->datagram_limit = [weak, id]
    {
        auto connection = weak.lock();
        if (!connection)
            return size_t{0};
        std::lock_guard<std::mutex> lock(connection->send_mutex);
        return connection->DatagramLimitLocked(id).value_or(0);
    };
    state->open = [weak, id](bool bidirectional)
    {
        auto connection = weak.lock();
        return connection ? connection->OpenStream(id, bidirectional) : StreamPtr{};
    };
    state->close = [weak, id](uint32_t code, std::string reason)
    {
        if (auto connection = weak.lock())
            connection->CloseSession(id, code, std::move(reason));
    };
    state->drain = [weak, id]
    {
        if (auto connection = weak.lock())
            connection->DrainSession(id);
    };
    return SessionPtr(new Session(std::move(state)));
}

bool detail::Endpoint::Connection::Activate(Stream &stream, const SessionPtr &opened)
{
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (!handle || closing)
            return false;
        session = opened;
        session_stream_id = stream.id;
        session_active = true;
    }
    ++owner.counters->sessions_accepted;
    ++owner.counters->active_sessions;
    session_used = true;
    stream.session_stream = true;
    return true;
}

void detail::Endpoint::Connection::Publish(const SessionPtr &opened)
{
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        session_published = true;
    }
    static constexpr const char *Accepted[] = {"CONNECT accepted, protocol draft-02",
                                               "CONNECT accepted, protocol draft-07",
                                               "CONNECT accepted, protocol draft-14"};
    owner.Log(LogLevel::Info, Accepted[static_cast<int>(opened->GetProtocolVersion())],
              opened->Id());
    const auto &on_session = owner.Config().on_session;
    if (!on_session)
        return;
    try
    {
        on_session(opened);
    }
    catch (...)
    {
        detail::RecordCallbackError(*owner.counters, *opened->impl_->counters);
        owner.Log(LogLevel::Error, "on_session callback threw", opened->Id());
        Shutdown(H3GeneralError);
    }
}

QUIC_STATUS detail::Endpoint::Connection::OnStream(Stream &stream, QUIC_STREAM_EVENT &event)
{
    if (stream.app)
        return OnAppStream(stream, event);
    switch (event.Type)
    {
    case QUIC_STREAM_EVENT_START_COMPLETE:
        if (QUIC_FAILED(event.START_COMPLETE.Status))
            Shutdown(H3StreamCreationError);
        else
            stream.id = event.START_COMPLETE.ID; // The client's CONNECT stream.
        break;
    case QUIC_STREAM_EVENT_RECEIVE:
        if (stream.finished)
            break;
        for (uint32_t i = 0, appended = 0; i < event.RECEIVE.BufferCount; ++i)
        {
            const auto &buffer = event.RECEIVE.Buffers[i];
            if (buffer.Length > MaxBufferedBytes - stream.input.size())
            {
                Shutdown(H3ExcessiveLoad);
                break;
            }
            stream.input.insert(stream.input.end(), buffer.Buffer, buffer.Buffer + buffer.Length);
            appended += buffer.Length;
            Process(stream);
            if (stream.app)
            {
                // Header consumed; MsQuic re-indicates the payload to OnAppStream.
                event.RECEIVE.TotalBufferLength = appended - stream.input.size();
                stream.input.clear();
                return QUIC_STATUS_CONTINUE;
            }
        }
        break;
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
        delete static_cast<SendBuffer *>(event.SEND_COMPLETE.ClientContext);
        --pending_sends;
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
        if (stream.kind == ControlStream || stream.kind == QpackEncoderStream ||
            stream.kind == QpackDecoderStream)
            Shutdown(H3ClosedCriticalStream);
        else if (client && stream.local && event.Type == QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED)
            // A rejecting server stops our CONNECT stream; its response may still follow.
            owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_SEND,
                                      H3NoError);
        else
        {
            if (client && stream.local && !stream.session_stream)
                Fail("CONNECT stream ended without a 2xx response");
            if (stream.session_stream)
                FinishSession(SessionCloseInfo{SessionCloseCause::PeerStreamEnded, 0, {}, {}});
            if (!stream.input.empty() || !stream.capsules.empty())
                Shutdown(H3FrameError);
            owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, H3NoError);
        }
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        if (stream.session_stream)
            FinishSession();
        Release(stream);
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

void detail::Endpoint::Connection::Release(Stream &stream)
{
    HQUIC quic = std::exchange(stream.handle, nullptr);
    bool deferred = false;
    if (stream.app)
    {
        auto &a = *stream.app->impl_;
        std::lock_guard<std::recursive_mutex> lock(a.mutex);
        deferred = a.close_deferred = a.handle_users > 0; // The last SetPriority closes it.
    }
    if (!deferred)
        owner.api->StreamClose(quic);
    std::lock_guard<std::mutex> lock(streams_mutex);
    streams.erase(quic);
}

std::vector<std::shared_ptr<detail::Endpoint::Stream>>
detail::Endpoint::Connection::StreamSnapshot()
{
    std::vector<std::shared_ptr<Stream>> result;
    std::lock_guard<std::mutex> lock(streams_mutex);
    for (auto &entry : streams)
        result.push_back(entry.second);
    return result;
}

void detail::Endpoint::Connection::Track(const std::shared_ptr<Stream> &stream)
{
    std::lock_guard<std::mutex> lock(streams_mutex);
    streams.emplace(stream->handle, stream);
}

static std::optional<uint32_t> ApplicationCode(uint64_t code)
{
    uint32_t result;
    return Http3ToWebTransportError(code, result) ? std::optional<uint32_t>(result) : std::nullopt;
}

StreamPtr detail::Endpoint::Connection::NewAppStream(const SessionPtr &owner_session,
                                                 bool bidirectional, bool local)
{
    auto impl = std::make_shared<libwt::Stream::Impl>();
    impl->api = owner.api;
    impl->session_id = owner_session->Id();
    impl->bidirectional = bidirectional;
    impl->local = local;
    impl->send_open = bidirectional || local;
    impl->queue_limit = owner.Config().stream_send_queue_bytes;
    impl->session = owner_session->impl_->counters;
    impl->total = owner.counters;
    return StreamPtr(new libwt::Stream(std::move(impl)));
}

StreamPtr detail::Endpoint::Connection::OpenStream(uint64_t id, bool bidirectional)
{
    std::unique_lock<std::mutex> lock(send_mutex);
    if (!handle || closing || !session_active || !session || session->Id() != id)
        return nullptr;
    auto stream = std::make_shared<Stream>();
    stream->connection = this;
    stream->local = true;
    stream->kind = bidirectional ? WebTransportStreamFrame : WebTransportUnidirectionalStream;
    stream->app = NewAppStream(session, bidirectional, true);
    auto &app = *stream->app->impl_;
    std::lock_guard<std::recursive_mutex> app_lock(app.mutex);
    if (QUIC_FAILED(owner.api->StreamOpen(handle,
                                          bidirectional ? QUIC_STREAM_OPEN_FLAG_NONE
                                                        : QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL,
                                          StreamCallback, stream.get(), &stream->handle)))
        return nullptr;
    app.handle = stream->handle;
    Track(stream);
    const auto session_stream = session_stream_id;
    // FinishSession now sees the stream and waits on app.mutex to close it.
    lock.unlock();
    stream->app->SetPriority(owner.Config().default_stream_priority);
    if (QUIC_FAILED(owner.api->StreamStart(
            stream->handle, QUIC_STREAM_START_FLAG_IMMEDIATE | QUIC_STREAM_START_FLAG_FAIL_BLOCKED |
                                QUIC_STREAM_START_FLAG_SHUTDOWN_ON_FAIL)))
    {
        // Only fails synchronously while the connection is closing; the handle stays
        // tracked and is closed with the connection, after any FinishSession snapshot.
        app.handle = nullptr;
        app.closed = true;
        return nullptr;
    }
    owner.Log(LogLevel::Debug, bidirectional ? "bidirectional stream opened"
                                             : "unidirectional stream opened",
              id);
    app.Totals(
        [](auto &c)
        {
            ++c.streams_opened;
            ++c.active_streams;
        });
    auto header = std::make_unique<SendBuffer>(StreamHeader(bidirectional, session_stream));
    header->stream = stream->app->impl_;
    if (QUIC_FAILED(owner.api->StreamSend(stream->handle, &header->buffer, 1, QUIC_SEND_FLAG_NONE,
                                          header.get())))
        owner.api->StreamShutdown(stream->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, H3GeneralError);
    else
        header.release();
    return stream->app;
}

void detail::Endpoint::Connection::AcceptStream(Stream &stream, uint64_t session_id,
                                            size_t header_bytes)
{
    const bool bidirectional = stream.kind == RequestStream;
    SessionPtr current;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (session_active && session && session_stream_id == session_id)
            current = session;
    }
    auto reject = [&](uint64_t code)
    {
        stream.finished = true;
        stream.input.clear();
        owner.api->StreamShutdown(stream.handle,
                                  bidirectional ? QUIC_STREAM_SHUTDOWN_FLAG_ABORT
                                                : QUIC_STREAM_SHUTDOWN_FLAG_ABORT_RECEIVE,
                                  code);
    };
    if (!current)
    {
        ++owner.counters->streams_rejected;
        return reject(WebTransportSessionGone);
    }
    auto &counters = *current->impl_->counters;
    const auto snapshot = StreamSnapshot();
    const auto active =
        std::count_if(snapshot.begin(), snapshot.end(),
                      [&](const auto &other)
                      {
                          return other->app && !other->local &&
                                 other->app->impl_->bidirectional == bidirectional &&
                                 !other->app->impl_->closed;
                      });
    Session::StreamHandler handler;
    {
        std::lock_guard<std::mutex> lock(current->impl_->handler_mutex);
        if (!current->impl_->closed)
            handler = current->impl_->stream_handler;
    }
    const size_t limit = bidirectional ? owner.Config().max_incoming_bidirectional_streams
                                       : owner.Config().max_incoming_unidirectional_streams;
    if (!handler || static_cast<size_t>(active) >= limit)
    {
        ++counters.streams_rejected;
        ++owner.counters->streams_rejected;
        return reject(H3RequestRejected);
    }
    stream.kind = bidirectional ? WebTransportStreamFrame : WebTransportUnidirectionalStream;
    stream.app = NewAppStream(current, bidirectional, false);
    stream.app->impl_->handle = stream.handle;
    stream.app->SetPriority(owner.Config().default_stream_priority);
    stream.app->impl_->id = stream.id;
    stream.input.erase(stream.input.begin(), stream.input.begin() + header_bytes);
    owner.Log(LogLevel::Debug, bidirectional ? "bidirectional stream started by peer"
                                             : "unidirectional stream started by peer",
              current->Id(), stream.id);
    stream.app->impl_->Totals(
        [](auto &c)
        {
            ++c.streams_accepted;
            ++c.active_streams;
        });
    try
    {
        handler(*current, stream.app);
    }
    catch (...)
    {
        detail::RecordCallbackError(*owner.counters, counters);
        owner.Log(LogLevel::Error, "stream handler threw", current->Id());
        owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT,
                                  WebTransportErrorToHttp3(0));
    }
}

void detail::Endpoint::Connection::Emit(const StreamPtr &app, StreamEvent event)
{
    auto &a = *app->impl_;
    libwt::Stream::EventHandler handler;
    {
        std::lock_guard<std::recursive_mutex> lock(a.mutex);
        if (!a.closed || event.type == StreamEventType::Closed)
            handler = a.event_handler;
    }
    if (!handler)
        return;
    try
    {
        handler(*app, event);
    }
    catch (...)
    {
        ++a.counters.callback_errors;
        detail::RecordCallbackError(*owner.counters, *a.session);
        owner.Log(LogLevel::Error, "stream event handler threw", a.session_id);
    }
}

void detail::Endpoint::Connection::CloseAppStream(Stream &stream)
{
    auto app = stream.app;
    auto &a = *app->impl_;
    libwt::Stream::EventHandler handler;
    libwt::Stream::DataHandler data;
    {
        std::lock_guard<std::recursive_mutex> lock(a.mutex);
        if (a.closed.exchange(true))
            return;
        a.handle = nullptr;
        a.send_open = false;
        handler = std::move(a.event_handler);
        data = std::move(a.data_handler);
    }
    owner.Log(LogLevel::Debug, "stream ended", a.session_id, a.id);
    a.Totals(
        [](auto &c)
        {
            ++c.streams_closed;
            --c.active_streams;
        });
    if (handler)
    {
        try
        {
            handler(*app, {StreamEventType::Closed, std::nullopt});
        }
        catch (...)
        {
            ++a.counters.callback_errors;
            detail::RecordCallbackError(*owner.counters, *a.session);
            owner.Log(LogLevel::Error, "stream event handler threw", a.session_id);
        }
    }
}

QUIC_STATUS detail::Endpoint::Connection::OnAppStream(Stream &stream, QUIC_STREAM_EVENT &event)
{
    const auto app = stream.app;
    auto &a = *app->impl_;
    switch (event.Type)
    {
    case QUIC_STREAM_EVENT_START_COMPLETE:
        if (QUIC_SUCCEEDED(event.START_COMPLETE.Status))
        {
            a.id = event.START_COMPLETE.ID;
            stream.id = event.START_COMPLETE.ID;
        }
        break;
    case QUIC_STREAM_EVENT_RECEIVE:
    {
        libwt::Stream::DataHandler handler;
        {
            std::lock_guard<std::recursive_mutex> lock(a.mutex);
            if (!a.closed)
                handler = a.data_handler;
            a.receive_paused = !handler;
        }
        if (!handler)
        {
            event.RECEIVE.TotalBufferLength = 0; // Pauses receive; flow control holds the peer.
            break;
        }
        for (uint32_t i = 0; i < event.RECEIVE.BufferCount; ++i)
        {
            const auto &buffer = event.RECEIVE.Buffers[i];
            if (!buffer.Length)
                continue;
            a.Traffic([&](auto &c) { c.RecordReceive(buffer.Length); });
            try
            {
                handler(*app, buffer.Buffer, buffer.Length);
            }
            catch (...)
            {
                ++a.counters.callback_errors;
                detail::RecordCallbackError(*owner.counters, *a.session);
                owner.Log(LogLevel::Error, "stream data handler threw", a.session_id);
                owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT,
                                          WebTransportErrorToHttp3(0));
                break;
            }
        }
        break;
    }
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
    {
        auto *buffer = static_cast<SendBuffer *>(event.SEND_COMPLETE.ClientContext);
        const auto size = buffer->app_bytes;
        delete buffer;
        a.Traffic([&](auto &c) { c.queued_bytes -= size; });
        bool drained = false;
        {
            std::lock_guard<std::recursive_mutex> lock(a.mutex);
            if (a.blocked && a.counters.queued_bytes <= a.queue_limit / 2)
                drained = std::exchange(a.blocked, false);
        }
        if (drained)
            Emit(app, {StreamEventType::Drained, std::nullopt});
        break;
    }
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        Emit(app, {StreamEventType::Finished, std::nullopt});
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        Emit(app, {StreamEventType::Reset, ApplicationCode(event.PEER_SEND_ABORTED.ErrorCode)});
        break;
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
    {
        {
            std::lock_guard<std::recursive_mutex> lock(a.mutex);
            if (a.handle && std::exchange(a.send_open, false))
                owner.api->StreamShutdown(a.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_SEND,
                                          event.PEER_RECEIVE_ABORTED.ErrorCode);
        }
        Emit(app,
             {StreamEventType::StopSending, ApplicationCode(event.PEER_RECEIVE_ABORTED.ErrorCode)});
        break;
    }
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        CloseAppStream(stream);
        Release(stream);
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API detail::Endpoint::Connection::StreamCallback(HQUIC, void *context,
                                                              QUIC_STREAM_EVENT *event)
{
    auto *stream = static_cast<Stream *>(context);
    auto connection = stream->connection->shared_from_this();
    std::shared_ptr<Stream> keep;
    {
        std::lock_guard<std::mutex> lock(connection->streams_mutex);
        keep = connection->streams.at(stream->handle);
    }
    try
    {
        return connection->OnStream(*stream, *event);
    }
    catch (...)
    {
        connection->Shutdown(H3GeneralError);
        return QUIC_STATUS_SUCCESS;
    }
}

QUIC_STATUS detail::Endpoint::Connection::OnEvent(QUIC_CONNECTION_EVENT &event)
{
    switch (event.Type)
    {
    case QUIC_CONNECTION_EVENT_CONNECTED:
        ++owner.counters->connections_connected;
        connected = true;
        if (!StartControl())
            Shutdown(H3GeneralError);
        break;
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
    {
        auto stream = std::make_shared<Stream>();
        stream->connection = this;
        stream->handle = event.PEER_STREAM_STARTED.Stream;
        if (!(event.PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL))
            stream->kind = RequestStream;
        uint32_t size = sizeof(stream->id);
        if (QUIC_FAILED(
                owner.api->GetParam(stream->handle, QUIC_PARAM_STREAM_ID, &size, &stream->id)))
        {
            owner.api->StreamClose(stream->handle);
            Shutdown(H3GeneralError);
            break;
        }
        Track(stream);
        owner.api->SetCallbackHandler(stream->handle, reinterpret_cast<void *>(StreamCallback),
                                      stream.get());
        const auto snapshot = StreamSnapshot();
        if (static_cast<size_t>(std::count_if(snapshot.begin(), snapshot.end(),
                                              [](const auto &s) { return !s->local; })) >
            size_t(owner.Config().max_incoming_bidirectional_streams) +
                owner.Config().max_incoming_unidirectional_streams + MaxStreamsPerConnection)
            Shutdown(H3ExcessiveLoad);
        break;
    }
    case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED:
        max_datagram = event.DATAGRAM_STATE_CHANGED.SendEnabled
                           ? event.DATAGRAM_STATE_CHANGED.MaxSendLength
                           : 0;
        owner.Log(LogLevel::Debug, "datagram size limit changed", {}, max_datagram);
        break;
    case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED:
    {
        const auto &buffer = *event.DATAGRAM_RECEIVED.Buffer;
        size_t offset = 0;
        uint64_t quarter;
        if (!ReadVarInt(buffer.Buffer, buffer.Length, offset, quarter))
        {
            ++owner.counters->datagrams_ignored;
            break;
        }
        SessionPtr current;
        {
            std::lock_guard<std::mutex> lock(send_mutex);
            if (session_active && quarter == session_stream_id / 4)
                current = session;
        }
        if (current)
        {
            detail::RecordReceive(*owner.counters, *current->impl_->counters,
                                  buffer.Length - offset);
            try
            {
                Session::DatagramHandler handler;
                {
                    std::lock_guard<std::mutex> lock(current->impl_->handler_mutex);
                    if (!current->impl_->closed)
                        handler = current->impl_->datagram_handler;
                }
                if (handler)
                    handler(*current, buffer.Buffer + offset, buffer.Length - offset);
            }
            catch (...)
            {
                detail::RecordCallbackError(*owner.counters, *current->impl_->counters);
                owner.Log(LogLevel::Error, "datagram handler threw", current->Id());
                Shutdown(H3GeneralError);
            }
        }
        else
        {
            ++owner.counters->datagrams_ignored;
        }
        break;
    }
    case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED:
        if (QUIC_DATAGRAM_SEND_STATE_IS_FINAL(event.DATAGRAM_SEND_STATE_CHANGED.State))
        {
            auto *buffer =
                static_cast<SendBuffer *>(event.DATAGRAM_SEND_STATE_CHANGED.ClientContext);
            switch (event.DATAGRAM_SEND_STATE_CHANGED.State)
            {
            case QUIC_DATAGRAM_SEND_ACKNOWLEDGED:
            case QUIC_DATAGRAM_SEND_ACKNOWLEDGED_SPURIOUS:
                detail::RecordFinalSend(*owner.counters, *buffer->session_counters,
                                        FinalSendOutcome::Acknowledged);
                break;
            case QUIC_DATAGRAM_SEND_LOST_DISCARDED:
                detail::RecordFinalSend(*owner.counters, *buffer->session_counters,
                                        FinalSendOutcome::Lost);
                break;
            case QUIC_DATAGRAM_SEND_CANCELED:
                detail::RecordFinalSend(*owner.counters, *buffer->session_counters,
                                        FinalSendOutcome::Canceled);
                break;
            default:
                break;
            }
            delete buffer;
            --pending_sends;
        }
        break;
    case QUIC_CONNECTION_EVENT_PEER_CERTIFICATE_RECEIVED:
        return OnCertificate(event);
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        closing = true;
        if (event.Type == QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER)
            Cause(SessionCloseCause::ConnectionLost, 0, {},
                  event.SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
        else if (event.SHUTDOWN_INITIATED_BY_TRANSPORT.Status == QUIC_STATUS_CONNECTION_IDLE)
            Cause(SessionCloseCause::IdleTimeout);
        else
            Cause(SessionCloseCause::ConnectionLost, 0, {},
                  static_cast<uint64_t>(event.SHUTDOWN_INITIATED_BY_TRANSPORT.Status));
        if (failure.empty())
            failure = event.Type == QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER
                          ? "closed by the server with error code " +
                                std::to_string(event.SHUTDOWN_INITIATED_BY_PEER.ErrorCode)
                          : "QUIC connection failed with status " +
                                std::to_string(event.SHUTDOWN_INITIATED_BY_TRANSPORT.Status);
    }
        FinishSession();
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
    {
        FinishSession();
        for (auto &stream : StreamSnapshot())
            if (stream->handle)
                owner.api->StreamClose(stream->handle);
        {
            std::lock_guard<std::mutex> lock(streams_mutex);
            streams.clear();
        }
        HQUIC old;
        {
            std::lock_guard<std::mutex> lock(send_mutex);
            old = handle;
            handle = nullptr;
            closing = true;
        }
        owner.api->ConnectionClose(old);
        if (client && !session_used)
            owner.OnFailure(failure.empty() ? "connection closed before a session" : failure);
        std::lock_guard<std::mutex> lock(owner.connections_mutex);
        owner.connections.erase(old);
        ++owner.counters->connections_closed;
        --owner.counters->active_connections;
        owner.connections_changed.notify_all();
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API detail::Endpoint::Connection::Callback(HQUIC, void *context,
                                                        QUIC_CONNECTION_EVENT *event)
{
    auto connection = static_cast<Connection *>(context)->shared_from_this();
    try
    {
        return connection->OnEvent(*event);
    }
    catch (...)
    {
        connection->Shutdown(H3GeneralError);
        return QUIC_STATUS_SUCCESS;
    }
}
} // namespace libwt
