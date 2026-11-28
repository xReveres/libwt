// Fixture for tests/StreamTest.py: a stream-heavy server whose behavior is selected by the
// CONNECT path and whose observations are printed as machine-readable "KEY a=b ..." lines.
// Usage: wt_stream_server PORT CERT KEY [default|limits|nohandler]
#include <libwt/Server.hpp>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
volatile std::sig_atomic_t stopped = 0;
std::atomic<bool> shutdown_requested{false};
void Signal(int)
{
    stopped = 1;
}

std::mutex output_mutex;
struct Line
{
    std::ostringstream text;
    template <class T> Line &operator<<(const T &value)
    {
        text << value;
        return *this;
    }
    ~Line()
    {
        std::lock_guard<std::mutex> lock(output_mutex);
        std::cout << text.str() << std::endl;
    }
};

const char *Name(libwt::SendResult result)
{
    switch (result)
    {
    case libwt::SendResult::Accepted:
        return "Accepted";
    case libwt::SendResult::TooLarge:
        return "TooLarge";
    case libwt::SendResult::QueueFull:
        return "QueueFull";
    case libwt::SendResult::Closed:
        return "Closed";
    default:
        return "Error";
    }
}

const char *Name(libwt::SessionCloseCause cause)
{
    static constexpr const char *names[] = {"LocalClose",     "PeerClose",    "PeerStreamEnded",
                                            "IdleTimeout",    "ConnectionLost", "ProtocolError",
                                            "EndpointStopped"};
    return names[size_t(cause)];
}

const char *Name(libwt::StreamEventType type)
{
    switch (type)
    {
    case libwt::StreamEventType::Drained:
        return "Drained";
    case libwt::StreamEventType::Finished:
        return "Finished";
    case libwt::StreamEventType::Reset:
        return "Reset";
    case libwt::StreamEventType::StopSending:
        return "StopSending";
    default:
        return "Closed";
    }
}

std::string Hex(const std::string &bytes)
{
    std::string out;
    char buffer[3];
    for (unsigned char byte : bytes)
    {
        std::snprintf(buffer, sizeof buffer, "%02x", byte);
        out += buffer;
    }
    return out;
}

enum class Mode
{
    Echo,
    Open,
    Reset,
    Queue,
    Pause,
    Close
};

struct SessionState
{
    Mode mode;
    std::mutex mutex;
    std::vector<libwt::StreamPtr> kept; // Server-opened streams, released in on_close.
    std::atomic<unsigned> closed_events{0};
};

struct StreamState
{
    std::mutex mutex;
    std::string received;
    uint64_t sum = 0;
    bool commanded = false;
};

std::string Id(uint64_t id)
{
    return id == UINT64_MAX ? "none" : std::to_string(id);
}

void OnData(const std::shared_ptr<SessionState> &session, const std::shared_ptr<StreamState> &state,
            libwt::Stream &stream, const uint8_t *data, size_t size)
{
    std::string_view view(reinterpret_cast<const char *>(data), size);
    switch (session->mode)
    {
    case Mode::Echo:
        if (stream.IsBidirectional())
            stream.Send(data, size);
        else
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->received.append(view);
        }
        break;
    case Mode::Open:
    {
        Line() << "RX id=" << Id(stream.Id()) << " local=" << stream.IsLocal()
               << " data=" << Hex(std::string(view));
        break;
    }
    case Mode::Reset:
    {
        // "reset N" / "stop N" act on the stream they arrive on, once.
        std::unique_lock<std::mutex> lock(state->mutex);
        if (state->commanded)
            break;
        state->commanded = true;
        lock.unlock();
        const std::string command(view);
        const auto code = static_cast<uint32_t>(std::stoul(command.substr(command.find(' ') + 1)));
        Line() << "CMD id=" << Id(stream.Id()) << " " << command;
        if (command.rfind("reset", 0) == 0)
            stream.Reset(code);
        else if (command.rfind("stop", 0) == 0)
            stream.StopSending(code);
        break;
    }
    case Mode::Queue:
    {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (std::exchange(state->commanded, true))
                break;
        }
        const std::string payload(70000, 'q');
        const auto size_result = stream.Send(payload.data(), 65537); // Larger than the queue.
        const auto first = stream.Send(payload.data(), 60000);
        const auto second = stream.Send(payload.data(), 10000); // 60000 + 10000 > queue.
        Line() << "QUEUE id=" << Id(stream.Id()) << " size=" << Name(size_result)
               << " first=" << Name(first) << " second=" << Name(second);
        break;
    }
    case Mode::Pause:
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->received.append(view); // Order and completeness are what matter.
        for (uint8_t byte : view)
            state->sum += byte;
        break;
    }
    case Mode::Close:
        break;
    }
}

void OnEvent(const std::shared_ptr<SessionState> &session,
             const std::shared_ptr<StreamState> &state, libwt::Stream &stream,
             const libwt::StreamEvent &event)
{
    {
        Line line;
        line << "EVENT session=" << stream.SessionId() << " id=" << Id(stream.Id())
             << " local=" << stream.IsLocal() << " bidi=" << stream.IsBidirectional()
             << " type=" << Name(event.type) << " code=";
        if (event.error_code)
            line << *event.error_code;
        else
            line << "none";
    }
    if (event.type == libwt::StreamEventType::Closed)
    {
        ++session->closed_events;
        const auto s = stream.GetStatistics();
        Line() << "STREAM_CLOSED session=" << stream.SessionId() << " id=" << Id(stream.Id())
               << " local=" << stream.IsLocal() << " bidi=" << stream.IsBidirectional()
               << " rx=" << s.bytes_received << " chunks=" << s.chunks_received
               << " tx=" << s.bytes_sent << " sends=" << s.sends
               << " rej_too_large=" << s.send_rejected_too_large
               << " rej_queue_full=" << s.send_rejected_queue_full
               << " rej_closed=" << s.send_rejected_closed << " errors=" << s.send_errors
               << " queued=" << s.queued_bytes << " callback_errors=" << s.callback_errors;
        return;
    }
    switch (session->mode)
    {
    case Mode::Echo:
        if (event.type == libwt::StreamEventType::Finished)
        {
            if (stream.IsBidirectional())
                stream.Finish();
            else
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                Line() << "UNI id=" << Id(stream.Id()) << " len=" << state->received.size()
                       << " data=" << Hex(state->received);
            }
        }
        else if (event.type == libwt::StreamEventType::Reset && stream.IsBidirectional())
            stream.Finish();
        break;
    case Mode::Reset:
    case Mode::Open:
    case Mode::Close:
        if (event.type == libwt::StreamEventType::StopSending)
            Line() << "SEND_AFTER_STOP id=" << Id(stream.Id())
                   << " result=" << Name(stream.Send("late", 4));
        // Finish our side of incoming bidirectional streams so they can close.
        if (!stream.IsLocal() && stream.IsBidirectional() &&
            (event.type == libwt::StreamEventType::Finished ||
             event.type == libwt::StreamEventType::Reset))
            stream.Finish();
        break;
    case Mode::Queue:
        if (event.type == libwt::StreamEventType::Drained)
        {
            const std::string payload(10000, 'd');
            const auto result = stream.Send(payload.data(), payload.size(), true);
            const auto after_fin = stream.Send("x", 1);
            Line() << "DRAINED id=" << Id(stream.Id()) << " send=" << Name(result)
                   << " after_fin=" << Name(after_fin);
        }
        break;
    case Mode::Pause:
        if (event.type == libwt::StreamEventType::Finished)
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            Line() << "PAUSE_FINISHED id=" << Id(stream.Id()) << " bytes=" << state->received.size()
                   << " sum=" << state->sum;
            const std::string reply = "total=" + std::to_string(state->received.size()) +
                                      " sum=" + std::to_string(state->sum);
            stream.Send(reply.data(), reply.size(), true);
        }
        break;
    }
}

void Stats(const char *tag, uint64_t session, const libwt::SessionStatistics &s)
{
    Line() << tag << " session=" << session << " opened=" << s.streams_opened
           << " accepted=" << s.streams_accepted << " rejected=" << s.streams_rejected
           << " closed=" << s.streams_closed << " active=" << s.active_streams
           << " rx=" << s.stream_bytes_received << " chunks=" << s.stream_chunks_received
           << " tx=" << s.stream_bytes_sent << " sends=" << s.stream_sends
           << " rej_too_large=" << s.stream_send_rejected_too_large
           << " rej_queue_full=" << s.stream_send_rejected_queue_full
           << " rej_closed=" << s.stream_send_rejected_closed << " errors=" << s.stream_send_errors
           << " queued=" << s.stream_queued_bytes << " callback_errors=" << s.callback_errors;
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 4 && argc != 5)
        return 2;
    const std::string variant = argc == 5 ? argv[4] : "default";
    libwt::ServerConfig config;
    config.port = static_cast<uint16_t>(std::stoi(argv[1]));
    config.certificate_file = argv[2];
    config.private_key_file = argv[3];
    config.stream_send_queue_bytes = 64 * 1024;
    if (variant == "limits")
    {
        config.max_incoming_bidirectional_streams = 2;
        config.max_incoming_unidirectional_streams = 2;
    }
    const std::map<std::string, Mode> modes{{"/echo", Mode::Echo},   {"/open", Mode::Open},
                                            {"/reset", Mode::Reset}, {"/queue", Mode::Queue},
                                            {"/pause", Mode::Pause}, {"/close", Mode::Close}};
    std::mutex mutex;
    std::vector<std::weak_ptr<libwt::Stream>> weak;
    std::vector<std::thread> threads;
    std::map<uint64_t, std::shared_ptr<SessionState>> states;
    std::atomic<uint64_t> sessions_seen{0};

    config.on_log = [](const libwt::LogRecord &record)
    {
        Line() << "LOG level=" << (record.level == libwt::LogLevel::Error ? "error" : "warning")
               << " message=" << record.message;
    };
    config.on_request = [&](const libwt::Request &request)
    { return modes.count(request.path) > 0; };
    config.on_session = [&](const libwt::SessionPtr &session)
    {
        auto state = std::make_shared<SessionState>();
        state->mode = modes.at(session->GetRequest().path);
        {
            std::lock_guard<std::mutex> lock(mutex);
            states[session->Id()] = state;
        }
        ++sessions_seen;
        Line() << "SESSION id=" << session->Id() << " path=" << session->GetRequest().path;
        session->SetDatagramHandler(
            [state](libwt::Session &active, const uint8_t *data, size_t size)
            {
                const std::string command(reinterpret_cast<const char *>(data), size);
                if (command.rfind("close", 0) == 0)
                {
                    // "close" or "close <code> <reason without spaces>".
                    std::istringstream arguments(command.substr(5));
                    uint32_t code = 0;
                    std::string reason;
                    arguments >> code >> reason;
                    active.Close(code, reason);
                }
                else if (command == "drain")
                    active.Drain();
                else if (command == "shutdown")
                    shutdown_requested = true;
                else if (command == "stats")
                    Stats("SESSION_STATS", active.Id(), active.GetStatistics());
                else if (command == "ids")
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    for (const auto &stream : state->kept)
                        Line() << "IDS id=" << Id(stream->Id())
                               << " bidi=" << stream->IsBidirectional()
                               << " local=" << stream->IsLocal()
                               << " session=" << stream->SessionId();
                    Line() << "IDS_DONE";
                }
                else if (command.rfind("uni-reset ", 0) == 0)
                {
                    // Server-opened unidirectional stream that is reset right away.
                    auto stream = active.OpenUnidirectionalStream();
                    auto stream_state = std::make_shared<StreamState>();
                    stream->SetEventHandler(
                        [state, stream_state](libwt::Stream &s, const libwt::StreamEvent &e)
                        { OnEvent(state, stream_state, s, e); });
                    stream->Send("partial", 7);
                    stream->Reset(static_cast<uint32_t>(std::stoul(command.substr(10))));
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->kept.push_back(stream);
                }
            });
        if (variant != "nohandler")
            session->SetStreamHandler(
                [&, state](libwt::Session &, const libwt::StreamPtr &stream)
                {
                    auto stream_state = std::make_shared<StreamState>();
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        weak.push_back(stream); // The handle itself is dropped on return.
                    }
                    Line() << "STREAM session=" << stream->SessionId() << " id=" << Id(stream->Id())
                           << " bidi=" << stream->IsBidirectional();
                    stream->SetEventHandler(
                        [state, stream_state](libwt::Stream &s, const libwt::StreamEvent &e)
                        { OnEvent(state, stream_state, s, e); });
                    auto set_data = [state, stream_state](libwt::Stream &target)
                    {
                        target.SetDataHandler(
                            [state, stream_state](libwt::Stream &s, const uint8_t *d, size_t n)
                            { OnData(state, stream_state, s, d, n); });
                    };
                    if (state->mode == Mode::Pause)
                    {
                        // Leave receiving paused; another thread installs the handler later.
                        std::lock_guard<std::mutex> lock(mutex);
                        threads.emplace_back(
                            [stream, set_data]
                            {
                                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                                Line() << "PAUSE_SET id=" << Id(stream->Id());
                                set_data(*stream);
                            });
                    }
                    else
                        set_data(*stream);
                });
        if (state->mode == Mode::Open || state->mode == Mode::Close)
        {
            auto bidi = session->OpenBidirectionalStream();
            auto uni = session->OpenUnidirectionalStream();
            if (!bidi || !uni)
                std::abort();
            Line() << "OPENED bidi_id=" << Id(bidi->Id()) << " uni_id=" << Id(uni->Id())
                   << " bidi_local=" << bidi->IsLocal() << " uni_bidi=" << uni->IsBidirectional();
            for (const auto &stream : {bidi, uni})
            {
                auto stream_state = std::make_shared<StreamState>();
                stream->SetEventHandler(
                    [state, stream_state](libwt::Stream &s, const libwt::StreamEvent &e)
                    { OnEvent(state, stream_state, s, e); });
                stream->SetDataHandler(
                    [state, stream_state](libwt::Stream &s, const uint8_t *d, size_t n)
                    { OnData(state, stream_state, s, d, n); });
                std::lock_guard<std::mutex> lock(mutex);
                weak.push_back(stream);
            }
            if (state->mode == Mode::Open)
            {
                bidi->Send("server-bidi", 11, true);
                uni->Send("server-uni", 10, true);
            }
            else
            {
                bidi->Send("keep-bidi", 9);
                uni->Send("keep-uni", 8);
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            state->kept = {bidi, uni};
        }
    };
    config.on_close = [&](const libwt::SessionPtr &session, const libwt::SessionCloseInfo &info)
    {
        std::shared_ptr<SessionState> state;
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = states.at(session->Id());
        }
        std::vector<libwt::StreamPtr> kept;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            kept = std::move(state->kept);
        }
        // Sends after close are rejected with Closed; do them before sampling the counters.
        const auto after_close = kept.empty() ? "n/a" : Name(kept.front()->Send("x", 1));
        // Every stream must have seen Closed before on_close runs.
        Stats("ON_CLOSE_STATS", session->Id(), session->GetStatistics());
        Line() << "ON_CLOSE session=" << session->Id() << " cause=" << Name(info.cause)
               << " code=" << info.code << " reason=" << info.reason
               << " same_info=" << (session->GetCloseInfo()->reason == info.reason)
               << " closed_events=" << state->closed_events
               << " send_after_close=" << after_close
               << " open_after_close=" << (session->OpenBidirectionalStream() ? "stream" : "null")
               << " open_uni_after_close="
               << (session->OpenUnidirectionalStream() ? "stream" : "null");
    };
    libwt::Server server(config);
    std::string error;
    if (!server.Start(error))
    {
        std::cerr << error << '\n';
        return 1;
    }
    std::signal(SIGTERM, Signal);
    std::cout << "READY" << std::endl;
    while (!stopped)
    {
        if (shutdown_requested.exchange(false))
            server.Shutdown(1500, 5, "deploy");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    server.Stop();
    for (auto &thread : threads)
        thread.join();
    const auto s = server.GetStatistics();
    size_t expired = 0;
    for (const auto &stream : weak)
        expired += stream.expired();
    Line() << "SERVER_STATS opened=" << s.streams_opened << " accepted=" << s.streams_accepted
           << " rejected=" << s.streams_rejected << " closed=" << s.streams_closed
           << " active=" << s.active_streams << " rx=" << s.stream_bytes_received
           << " chunks=" << s.stream_chunks_received << " tx=" << s.stream_bytes_sent
           << " sends=" << s.stream_sends << " rej_too_large=" << s.stream_send_rejected_too_large
           << " rej_queue_full=" << s.stream_send_rejected_queue_full
           << " rej_closed=" << s.stream_send_rejected_closed << " errors=" << s.stream_send_errors
           << " queued=" << s.stream_queued_bytes << " sessions=" << s.sessions_accepted
           << " callback_errors=" << s.callback_errors << " sessions_closed=" << s.sessions_closed
           << " active_sessions=" << s.active_sessions;
    Line() << "WEAK expired=" << expired << " total=" << weak.size();
    return 0;
}
