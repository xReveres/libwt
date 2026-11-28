// Drives one Endpoint::Connection through MsQuic events built from the fuzzer input, on a
// fake QUIC_API_TABLE. Input: a header byte (bit 0 client, bit 1 Admit result, bit 2 stream
// limits 1/1), then operations; see Run. Invariants are checked after every operation.
#include "Endpoint.hpp"
#include <cstdio>
#include <cstdlib>
#include <map>

using namespace libwt;
using namespace libwt::detail;

namespace
{
void Violation(const char *what)
{
    std::fprintf(stderr, "invariant violated: %s\n", what);
    std::abort();
}

struct Entry
{
    QUIC_STREAM_CALLBACK_HANDLER handler;
    void *context;
    uint64_t id;
    bool receives = true; // False for streams we opened unidirectionally.
};

struct Fake
{
    Endpoint::Connection *connection = nullptr;
    std::map<HQUIC, Entry> streams; // Handles in creation order.
    std::vector<std::pair<HQUIC, void *>> stream_sends;
    std::vector<void *> datagram_sends;
    uintptr_t next_handle = 0x1000;
    uint64_t next_peer_id[2] = {0, 0}; // Bidirectional, unidirectional.
    unsigned shutdowns = 0;
    SessionPtr session;

    void NoApiAfterClosing(const char *call)
    {
        if (connection && connection->closing)
            Violation(call);
    }
    QUIC_STATUS Deliver(HQUIC handle, QUIC_STREAM_EVENT &event)
    {
        const auto &entry = streams.at(handle);
        return entry.handler(handle, entry.context, &event);
    }
    void CompleteSends()
    {
        auto sends = std::move(stream_sends);
        stream_sends.clear();
        for (const auto &[handle, context] : sends)
        {
            QUIC_STREAM_EVENT event{};
            event.Type = QUIC_STREAM_EVENT_SEND_COMPLETE;
            event.SEND_COMPLETE.ClientContext = context;
            if (streams.count(handle))
                Deliver(handle, event);
            else
                delete static_cast<Endpoint::SendBuffer *>(context);
        }
        auto datagrams = std::move(datagram_sends);
        datagram_sends.clear();
        for (void *context : datagrams)
        {
            QUIC_CONNECTION_EVENT event{};
            event.Type = QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED;
            event.DATAGRAM_SEND_STATE_CHANGED.ClientContext = context;
            event.DATAGRAM_SEND_STATE_CHANGED.State = QUIC_DATAGRAM_SEND_ACKNOWLEDGED;
            Endpoint::Connection::Callback(connection->handle, connection, &event);
        }
    }
} fake;

QUIC_STATUS QUIC_API StreamOpen(HQUIC, QUIC_STREAM_OPEN_FLAGS flags,
                                QUIC_STREAM_CALLBACK_HANDLER handler, void *context, HQUIC *stream)
{
    fake.NoApiAfterClosing("StreamOpen after the connection started closing");
    *stream = reinterpret_cast<HQUIC>(fake.next_handle += 16);
    fake.streams[*stream] = {handler, context, 1, !(flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL)};
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API StreamStart(HQUIC, QUIC_STREAM_START_FLAGS)
{
    fake.NoApiAfterClosing("StreamStart after the connection started closing");
    return QUIC_STATUS_SUCCESS;
}

void QUIC_API StreamClose(HQUIC stream)
{
    auto &sends = fake.stream_sends;
    for (auto it = sends.begin(); it != sends.end();)
        if (it->first == stream)
        {
            delete static_cast<Endpoint::SendBuffer *>(it->second);
            it = sends.erase(it);
        }
        else
            ++it;
    fake.streams.erase(stream);
}

QUIC_STATUS QUIC_API StreamShutdown(HQUIC, QUIC_STREAM_SHUTDOWN_FLAGS, QUIC_UINT62)
{
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API StreamSend(HQUIC stream, const QUIC_BUFFER *, uint32_t, QUIC_SEND_FLAGS,
                                void *context)
{
    fake.NoApiAfterClosing("StreamSend after the connection started closing");
    fake.stream_sends.emplace_back(stream, context);
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API StreamReceiveSetEnabled(HQUIC, BOOLEAN)
{
    return QUIC_STATUS_SUCCESS;
}

void QUIC_API SetCallbackHandler(HQUIC stream, void *handler, void *context)
{
    auto &entry = fake.streams.at(stream);
    entry.handler = reinterpret_cast<QUIC_STREAM_CALLBACK_HANDLER>(handler);
    entry.context = context;
}

QUIC_STATUS QUIC_API SetParam(HQUIC, uint32_t, uint32_t, const void *)
{
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API GetParam(HQUIC handle, uint32_t param, uint32_t *size, void *buffer)
{
    if (param != QUIC_PARAM_STREAM_ID)
        return QUIC_STATUS_NOT_SUPPORTED;
    *size = sizeof(uint64_t);
    *static_cast<uint64_t *>(buffer) = fake.streams.at(handle).id;
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API DatagramSend(HQUIC, const QUIC_BUFFER *, uint32_t, QUIC_SEND_FLAGS,
                                  void *context)
{
    fake.NoApiAfterClosing("DatagramSend after the connection started closing");
    fake.datagram_sends.push_back(context);
    return QUIC_STATUS_SUCCESS;
}

void QUIC_API ConnectionShutdown(HQUIC, QUIC_CONNECTION_SHUTDOWN_FLAGS, QUIC_UINT62)
{
    if (++fake.shutdowns > 1)
        Violation("ConnectionShutdown called twice");
}

void QUIC_API ConnectionClose(HQUIC)
{
}

struct Harness : Endpoint
{
    EndpointConfig config;
    bool admit = false;
    const EndpointConfig &Config() const override { return config; }
    bool Admit(const Request &) override { return admit; }
};

struct Input
{
    const uint8_t *data;
    size_t size, position = 0;
    bool More() const { return position < size; }
    uint8_t Byte() { return More() ? data[position++] : 0; }
    // Up to count input bytes, fewer at the end of the input.
    Bytes Take(size_t count)
    {
        count = std::min(count, size - position);
        Bytes result(data + position, data + position + count);
        position += count;
        return result;
    }
};

void Check(Endpoint::Connection &connection)
{
    if (connection.pending_sends > MaxPendingSends)
        Violation("pending_sends above MaxPendingSends");
    for (const auto &stream : connection.StreamSnapshot())
        if (stream->input.size() > MaxBufferedBytes || stream->capsules.size() > MaxBufferedBytes)
            Violation("stream buffer above MaxBufferedBytes");
}

// Delivers a RECEIVE like MsQuic: when the library consumed a header and returns
// QUIC_STATUS_CONTINUE, the rest of the buffer is indicated again.
void Receive(HQUIC handle, const Bytes &bytes)
{
    QUIC_BUFFER buffer{static_cast<uint32_t>(bytes.size()), const_cast<uint8_t *>(bytes.data())};
    QUIC_STREAM_EVENT event{};
    event.Type = QUIC_STREAM_EVENT_RECEIVE;
    event.RECEIVE.TotalBufferLength = bytes.size();
    event.RECEIVE.Buffers = &buffer;
    event.RECEIVE.BufferCount = 1;
    if (fake.Deliver(handle, event) == QUIC_STATUS_CONTINUE &&
        event.RECEIVE.TotalBufferLength < bytes.size() && fake.streams.count(handle))
    {
        buffer.Buffer += event.RECEIVE.TotalBufferLength;
        buffer.Length -= static_cast<uint32_t>(event.RECEIVE.TotalBufferLength);
        event.RECEIVE.TotalBufferLength = buffer.Length;
        fake.Deliver(handle, event);
    }
}

void Run(const uint8_t *data, size_t size)
{
    Input input{data, size};
    const uint8_t header = input.Byte();
    const bool client = header & 1;
    Harness owner;
    QUIC_API_TABLE api{};
    api.StreamOpen = StreamOpen;
    api.StreamStart = StreamStart;
    api.StreamClose = StreamClose;
    api.StreamShutdown = StreamShutdown;
    api.StreamSend = StreamSend;
    api.StreamReceiveSetEnabled = StreamReceiveSetEnabled;
    api.SetCallbackHandler = SetCallbackHandler;
    api.SetParam = SetParam;
    api.GetParam = GetParam;
    api.DatagramSend = DatagramSend;
    api.ConnectionShutdown = ConnectionShutdown;
    api.ConnectionClose = ConnectionClose;
    owner.api = &api;
    owner.admit = header & 2;
    if (header & 4)
        owner.config.max_incoming_bidirectional_streams =
            owner.config.max_incoming_unidirectional_streams = 1;
    owner.config.on_session = [](const SessionPtr &session)
    {
        fake.session = session;
        session->SetDatagramHandler([](Session &, const uint8_t *, size_t) {});
        session->SetStreamHandler(
            [](Session &, const StreamPtr &stream)
            {
                stream->SetDataHandler([](Stream &, const uint8_t *, size_t) {});
                stream->SetEventHandler([](Stream &, const StreamEvent &) {});
            });
    };
    fake = Fake();
    auto connection = std::make_shared<Endpoint::Connection>(
        owner, reinterpret_cast<HQUIC>(0x1), client);
    fake.connection = connection.get();
    connection->authority = "example.com";
    connection->path = "/";
    connection->origin = "https://example.com";
    auto event = [&](QUIC_CONNECTION_EVENT &e)
    { Endpoint::Connection::Callback(connection->handle, connection.get(), &e); };
    QUIC_CONNECTION_EVENT connected{};
    connected.Type = QUIC_CONNECTION_EVENT_CONNECTED;
    event(connected);
    Check(*connection);
    // The index-th stream (modulo their number); data and FIN only reach streams that receive.
    auto pick = [&](bool receiving = false) -> HQUIC
    {
        const uint8_t index = input.Byte();
        std::vector<HQUIC> candidates;
        for (const auto &[handle, entry] : fake.streams)
            if (entry.receives || !receiving)
                candidates.push_back(handle);
        return candidates.empty() ? nullptr : candidates[index % candidates.size()];
    };
    while (input.More())
    {
        switch (input.Byte() % 8)
        {
        case 0: // New peer-initiated bidirectional (0) or unidirectional (1) stream.
        case 1:
        {
            const bool unidirectional = input.Byte() & 1;
            QUIC_CONNECTION_EVENT e{};
            e.Type = QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED;
            e.PEER_STREAM_STARTED.Stream = reinterpret_cast<HQUIC>(fake.next_handle += 16);
            e.PEER_STREAM_STARTED.Flags =
                unidirectional ? QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL : QUIC_STREAM_OPEN_FLAG_NONE;
            // Client-initiated IDs end in 0/2; those initiated by a server end in 1/3.
            fake.streams[e.PEER_STREAM_STARTED.Stream] = {
                nullptr, nullptr,
                4 * fake.next_peer_id[unidirectional]++ + (client ? 1 : 0) +
                    (unidirectional ? 2 : 0)};
            event(e);
            break;
        }
        case 2: // Data chunk of up to 255 bytes taken from the input.
            if (const auto handle = pick(true))
            {
                const size_t length = input.Byte();
                Receive(handle, input.Take(length));
            }
            break;
        case 3: // Filler: up to 65535 copies of one byte, to cross the buffer limits.
            if (const auto handle = pick(true))
            {
                const size_t length = input.Byte() | input.Byte() << 8;
                Receive(handle, Bytes(length, input.Byte()));
            }
            break;
        case 4: // FIN or abort from the peer, or the stream finishing.
        {
            static const QUIC_STREAM_EVENT_TYPE types[] = {
                QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN, QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN,
                QUIC_STREAM_EVENT_PEER_SEND_ABORTED, QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED,
                QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE};
            QUIC_STREAM_EVENT e{};
            e.Type = types[input.Byte() % 5];
            if (const auto handle = pick(e.Type == QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN ||
                                         e.Type == QUIC_STREAM_EVENT_PEER_SEND_ABORTED))
                fake.Deliver(handle, e);
            break;
        }
        case 5: // Datagram of up to 255 bytes taken from the input.
        {
            const auto bytes = input.Take(input.Byte());
            QUIC_BUFFER buffer{static_cast<uint32_t>(bytes.size()),
                               const_cast<uint8_t *>(bytes.data())};
            QUIC_CONNECTION_EVENT e{};
            e.Type = QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED;
            e.DATAGRAM_RECEIVED.Buffer = &buffer;
            event(e);
            break;
        }
        case 6: // Application actions on the session.
            switch (input.Byte() % 5)
            {
            case 0:
                if (fake.session)
                    fake.session->TrySendDatagram("datagram", 8);
                break;
            case 1:
                if (fake.session)
                    fake.session->Close(input.Byte(), "bye");
                break;
            case 2:
                if (fake.session)
                    if (auto stream = fake.session->OpenBidirectionalStream())
                        stream->Send("stream", 6, input.Byte() & 1);
                break;
            case 3:
            {
                QUIC_CONNECTION_EVENT e{};
                e.Type = QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED;
                e.DATAGRAM_STATE_CHANGED.SendEnabled = input.Byte() & 1;
                e.DATAGRAM_STATE_CHANGED.MaxSendLength = input.Byte() << 4;
                event(e);
                break;
            }
            default:
            {
                QUIC_CONNECTION_EVENT e{};
                e.Type = QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER;
                e.SHUTDOWN_INITIATED_BY_PEER.ErrorCode = input.Byte();
                event(e);
            }
            }
            break;
        default: // MsQuic reports every outstanding send as complete.
            fake.CompleteSends();
        }
        Check(*connection);
    }
    // Tear down in MsQuic's order: sends, streams, then the connection.
    fake.CompleteSends();
    std::vector<HQUIC> handles;
    for (const auto &entry : fake.streams)
        handles.push_back(entry.first);
    for (const auto handle : handles)
    {
        QUIC_STREAM_EVENT e{};
        e.Type = QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE;
        fake.Deliver(handle, e);
    }
    QUIC_CONNECTION_EVENT complete{};
    complete.Type = QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE;
    event(complete);
    fake.session.reset();
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    Run(data, size);
    return 0;
}
