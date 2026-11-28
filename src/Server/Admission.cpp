#include "ServerImpl.hpp"

namespace libwt
{
using namespace detail;

void detail::Endpoint::Connection::Reject(Stream &stream, unsigned status)
{
    ++owner.counters->sessions_rejected;
    owner.Log(LogLevel::Warning, "CONNECT rejected with HTTP status", {}, status);
    stream.finished = true;
    Send(stream, Response(status), QUIC_SEND_FLAG_FIN);
    owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_RECEIVE,
                              H3RequestRejected);
}

void detail::Endpoint::Connection::TryOpen(Stream &stream)
{
    if (!stream.pending_connect || !settings_received || stream.finished)
        return;
    stream.pending_connect = false;
    if (!peer_settings.datagrams || !peer_settings.versions)
    {
        Reject(stream, 400);
        return;
    }
    if (session_used || going_away)
    {
        ++owner.counters->sessions_rejected;
        owner.Log(LogLevel::Warning,
                  "CONNECT rejected: the connection has a session or is going away");
        stream.finished = true;
        owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT,
                                  H3RequestRejected);
        return;
    }
    Request incoming = request;
    incoming.authority = stream.headers.authority;
    incoming.path = stream.headers.path;
    incoming.origin = stream.headers.origin;
    bool accepted = false;
    try
    {
        accepted = owner.Admit(incoming);
    }
    catch (...)
    {
        ++owner.counters->callback_errors;
        owner.Log(LogLevel::Error, "on_request callback threw");
    }
    if (!accepted)
    {
        Reject(stream, 403);
        return;
    }
    auto opened = NewSession(std::move(incoming));
    if (!Activate(stream, opened))
    {
        Reject(stream, 403);
        return;
    }
    if (!Send(stream, Response(200, stream.headers.draft02)))
        FinishSession();
    else
        Publish(opened);
}
} // namespace libwt
