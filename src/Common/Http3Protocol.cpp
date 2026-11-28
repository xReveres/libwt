#include "Endpoint.hpp"

namespace libwt
{
using namespace detail;

bool detail::Endpoint::Connection::Capsules(Stream &stream, const uint8_t *data, size_t size)
{
    if (size > MaxBufferedBytes - stream.capsules.size())
        return false;
    stream.capsules.insert(stream.capsules.end(), data, data + size);
    size_t consumed = 0;
    while (consumed < stream.capsules.size())
    {
        size_t offset = consumed;
        uint64_t type, length;
        if (!ReadVarInt(stream.capsules.data(), stream.capsules.size(), offset, type) ||
            !ReadVarInt(stream.capsules.data(), stream.capsules.size(), offset, length))
            break;
        if (length > MaxBufferedBytes)
            return false;
        if (length > stream.capsules.size() - offset)
            break;
        consumed = offset + static_cast<size_t>(length);
        if (type == CloseWebTransportSessionCapsule)
        {
            if (length < MinCloseCapsuleBytes || length > MaxCloseCapsuleBytes)
                return false;
            stream.finished = true;
            FinishSession(ParseCloseCapsule(stream.capsules.data() + offset, length));
            if (!stream.fin_sent.exchange(true))
                Send(stream, {}, QUIC_SEND_FLAG_FIN);
            stream.capsules.clear();
            return true;
        }
        if (type == DrainWebTransportSessionCapsule)
        {
            if (length != 0)
                return false;
            PeerDrain();
        }
        // Unknown capsules and draft flow control capsules are ignored.
    }
    stream.capsules.erase(stream.capsules.begin(), stream.capsules.begin() + consumed);
    return true;
}

void detail::Endpoint::Connection::Process(Stream &stream)
{
    if (std::lock_guard<std::mutex> lock(send_mutex); closing)
        return; // Input buffered before Shutdown must not open streams or send.
    size_t consumed = 0;
    if (stream.kind == UINT64_MAX)
    {
        if (!ReadVarInt(stream.input.data(), stream.input.size(), consumed, stream.kind))
            return;
        if (stream.kind == WebTransportUnidirectionalStream)
        {
            size_t offset = 0;
            uint64_t type, session_id;
            stream.kind = UINT64_MAX; // Until the session ID is complete.
            if (ParseStreamHeader(stream.input.data(), stream.input.size(), offset, type,
                                  session_id))
            {
                stream.kind = WebTransportUnidirectionalStream;
                AcceptStream(stream, session_id, offset);
            }
            return;
        }
        if (stream.kind == ControlStream || stream.kind == QpackEncoderStream ||
            stream.kind == QpackDecoderStream)
        {
            const unsigned bit = 1u << stream.kind;
            if (critical_streams & bit)
            {
                Shutdown(H3StreamCreationError);
                return;
            }
            critical_streams |= bit;
        }
        else
        {
            // Server push and unknown stream types are not supported.
            stream.finished = true;
            stream.input.clear();
            owner.api->StreamShutdown(stream.handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_RECEIVE,
                                      H3NoError);
            return;
        }
    }
    if (stream.kind == QpackEncoderStream || stream.kind == QpackDecoderStream)
    {
        for (size_t i = consumed; i < stream.input.size(); ++i)
        {
            // With advertised table capacity 0 the only valid encoder
            // instruction is Set Capacity 0; no decoder ACK is expected.
            if (stream.kind == QpackDecoderStream || stream.input[i] != QpackSetCapacityZero)
            {
                Shutdown(stream.kind == QpackEncoderStream ? QpackEncoderStreamError
                                                           : QpackDecoderStreamError);
                return;
            }
        }
        stream.input.clear();
        return;
    }
    while (consumed < stream.input.size() && !stream.finished)
    {
        size_t offset = consumed;
        uint64_t type, length;
        if (!ReadVarInt(stream.input.data(), stream.input.size(), offset, type))
            break;
        if (stream.kind == RequestStream && !stream.local && !stream.headers_seen &&
            type == WebTransportStreamFrame)
        {
            uint64_t session_id;
            offset = consumed;
            if (ParseStreamHeader(stream.input.data(), stream.input.size(), offset, type,
                                  session_id))
                AcceptStream(stream, session_id, offset);
            return;
        }
        if (!ReadVarInt(stream.input.data(), stream.input.size(), offset, length))
            break;
        if (length > MaxHeadersBytes)
        {
            Shutdown(H3ExcessiveLoad);
            return;
        }
        if (length > stream.input.size() - offset)
            break;
        const auto *payload = stream.input.data() + offset;
        if (stream.kind == ControlStream)
        {
            if (!settings_received)
            {
                if (type != SettingsFrame)
                {
                    Shutdown(H3MissingSettings);
                    return;
                }
                if (!ParseSettings(payload, length, peer_settings))
                {
                    Shutdown(H3SettingsError);
                    return;
                }
                settings_received = true;
                owner.Log(LogLevel::Debug,
                          peer_settings.datagrams ? "peer SETTINGS with datagrams, version mask"
                                                  : "peer SETTINGS without datagrams, version mask",
                          {}, peer_settings.versions);
                if (client)
                {
                    if (!peer_settings.datagrams || !peer_settings.versions)
                        Fail("server does not support WebTransport with datagrams");
                    else if (!SendConnect())
                        Fail("cannot open the CONNECT stream");
                }
                else
                    for (auto &other : StreamSnapshot())
                    {
                        if (other->kind != RequestStream)
                            continue;
                        TryOpen(*other);
                        if (!other->pending_connect && !other->finished)
                            Process(*other);
                    }
            }
            else if (type == SettingsFrame || type == DataFrame || type == HeadersFrame ||
                     type == PushPromiseFrame || type == ReservedFrame2 || type == ReservedFrame6 ||
                     type == ReservedFrame8 || type == ReservedFrame9)
            {
                Shutdown(H3FrameUnexpected);
                return;
            }
            else if (type == GoawayFrame || type == CancelPushFrame || type == MaxPushIdFrame)
            {
                size_t cursor = 0;
                uint64_t value;
                if (!ReadVarInt(payload, length, cursor, value) || cursor != length)
                {
                    Shutdown(H3FrameError);
                    return;
                }
                if (type == GoawayFrame)
                {
                    for (auto &other : StreamSnapshot())
                        if (client && !session_used && other->local &&
                            other->kind == RequestStream && other->id <= value)
                            Fail("server is going away"); // The CONNECT will not be processed.
                    PeerDrain();
                }
            }
        }
        else if (type == HeadersFrame)
        {
            if (stream.headers_seen)
            {
                Shutdown(H3FrameUnexpected);
                return;
            }
            stream.headers_seen = true;
            if (client)
            {
                // Only the CONNECT stream carries HTTP; server-opened ones are WebTransport.
                if (!stream.local)
                {
                    Shutdown(H3StreamCreationError);
                    return;
                }
                if (!DecodeResponseHeaders(payload, length, stream.id, stream.headers))
                {
                    Shutdown(QpackDecompressionFailed);
                    return;
                }
                OnResponse(stream);
            }
            else
            {
                if (!DecodeConnectHeaders(payload, length, stream.id, stream.headers))
                {
                    Shutdown(QpackDecompressionFailed);
                    return;
                }
                stream.pending_connect = true;
                TryOpen(stream);
            }
        }
        else if (type == DataFrame)
        {
            if (!stream.headers_seen)
            {
                Shutdown(H3FrameUnexpected);
                return;
            }
            if (stream.pending_connect)
                break; // Wait for SETTINGS on another stream.
            if (!stream.session_stream || !Capsules(stream, payload, length))
            {
                Shutdown(H3MessageError);
                return;
            }
        }
        else if (type == SettingsFrame || type == PushPromiseFrame || type == CancelPushFrame ||
                 type == GoawayFrame || type == MaxPushIdFrame || type == ReservedFrame2 ||
                 type == ReservedFrame6 || type == ReservedFrame8 || type == ReservedFrame9)
        {
            Shutdown(H3FrameUnexpected);
            return;
        }
        consumed = offset + static_cast<size_t>(length);
    }
    stream.input.erase(stream.input.begin(), stream.input.begin() + consumed);
}
} // namespace libwt
