#include <node_api.h>
#include <libwt/Client.hpp>
#include <libwt/Server.hpp>
#include <openssl/evp.h> // Node's bundled OpenSSL: SHA-256 for certificate hashes.
#include <array>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
struct SessionHandle
{
    libwt::SessionPtr session;
    std::atomic<uint64_t> dropped_datagrams{0};
    std::atomic<bool> closed{false};
};
struct StreamHandle
{
    libwt::StreamPtr stream;
    uint64_t bridge_id = 0; // Bridge-assigned: the QUIC id is unknown for new local streams.
    uint64_t session_id = 0;
    // Guarded by Native::mutex.
    size_t buffered = 0; // Received bytes queued for JavaScript.
    bool paused = false; // Native data handler removed; QUIC flow control holds the peer.
    bool hold = false;   // JavaScript asked to keep the stream paused (its reader is full).
    bool drain_queued = false;
};
struct Event
{
    std::string type;
    uint64_t id = 0;
    std::vector<uint8_t> data;
    std::shared_ptr<SessionHandle> handle;
    std::shared_ptr<StreamHandle> stream;
    std::optional<uint32_t> code;
    std::optional<libwt::LogRecord> record;
    std::optional<libwt::SessionCloseInfo> close;
    Event(std::string kind, uint64_t session_id, std::shared_ptr<SessionHandle> session)
        : type(std::move(kind)), id(session_id), handle(std::move(session))
    {
    }
};
struct Entry
{
    std::shared_ptr<SessionHandle> handle;
};
void CleanupHook(void *data);
struct Native
{
    std::mutex mutex;
    std::deque<Event> events;
    std::unordered_map<uint64_t, Entry> sessions;
    size_t lifecycle_used = 0;
    size_t lifecycle_limit = 0;
    size_t dropped_datagrams = 0;
    size_t queued_datagrams = 0;
    size_t datagram_limit = 1024;
    size_t queued_logs = 0;
    size_t dropped_logs = 0;
    std::unordered_map<uint64_t, std::shared_ptr<StreamHandle>> streams;
    uint64_t next_stream = 1;
    // Per-stream receive backpressure: pause above High, resume once JavaScript has
    // consumed the queue (at or below Low).
    static constexpr size_t StreamHigh = 256 * 1024;
    static constexpr size_t StreamLow = 64 * 1024;
    static constexpr size_t LogLimit = 256;
    std::unique_ptr<libwt::Server> server; // Exactly one of server and client is set.
    std::unique_ptr<libwt::Client> client;
    // Wakes JavaScript to poll. Set only while the endpoint runs; Stop() waits for all native
    // callbacks before clearing it.
    napi_threadsafe_function tsfn = nullptr;
    napi_env hook_env = nullptr; // Set while the environment cleanup hook is registered.
    std::atomic<bool> wake_pending{false};
    void Release()
    {
        if (!tsfn)
            return;
        if (hook_env)
            napi_remove_env_cleanup_hook(hook_env, CleanupHook, this);
        napi_release_threadsafe_function(tsfn, napi_tsfn_release);
        tsfn = nullptr;
    }
    void Stop()
    {
        if (server)
            server->Stop();
        if (client)
            client->Close();
        Release();
    }
    libwt::EndpointStatistics Statistics() const
    {
        return server ? server->GetStatistics() : client->GetStatistics();
    }
    ~Native() { Stop(); }
};

void CleanupHook(void *data)
{
    auto *state = static_cast<Native *>(data);
    state->hook_env = nullptr;
    state->Stop();
}
// One wake-up per batch: Poll clears the flag before taking the queue.
void Wake(Native *state)
{
    if (state->tsfn && !state->wake_pending.exchange(true))
        napi_call_threadsafe_function(state->tsfn, nullptr, napi_tsfn_nonblocking);
}
// Wakes JavaScript on scope exit; declared before the lock, so it runs after the unlock.
struct WakeOnExit
{
    Native *state;
    bool armed = false;
    ~WakeOnExit()
    {
        if (armed)
            Wake(state);
    }
};
void CallPoll(napi_env env, napi_value poll, void *, void *)
{
    napi_value undefined;
    if (env && poll && napi_get_undefined(env, &undefined) == napi_ok)
        napi_call_function(env, undefined, poll, 0, nullptr, nullptr);
}

void Check(napi_env env, napi_status status)
{
    if (status != napi_ok)
    {
        const napi_extended_error_info *info = nullptr;
        napi_get_last_error_info(env, &info);
        throw std::runtime_error(info && info->error_message ? info->error_message
                                                             : "Node-API failure");
    }
}
napi_value String(napi_env env, const std::string &value)
{
    napi_value result;
    Check(env, napi_create_string_utf8(env, value.c_str(), value.size(), &result));
    return result;
}
napi_value Big(napi_env env, uint64_t value)
{
    napi_value result;
    Check(env, napi_create_bigint_uint64(env, value, &result));
    return result;
}
std::string Text(napi_env env, napi_value value)
{
    napi_valuetype type;
    Check(env, napi_typeof(env, value, &type));
    if (type != napi_string)
        throw std::invalid_argument("Expected string");
    size_t length;
    Check(env, napi_get_value_string_utf8(env, value, nullptr, 0, &length));
    std::string result(length + 1, '\0');
    Check(env, napi_get_value_string_utf8(env, value, result.data(), result.size(), &length));
    result.resize(length);
    return result;
}
void Set(napi_env env, napi_value object, const char *key, napi_value value)
{
    Check(env, napi_set_named_property(env, object, key, value));
}
void SetBig(napi_env env, napi_value object, const char *key, uint64_t value)
{
    Set(env, object, key, Big(env, value));
}
void SetBool(napi_env env, napi_value object, const char *key, bool value)
{
    napi_value result;
    Check(env, napi_get_boolean(env, value, &result));
    Set(env, object, key, result);
}
napi_value Object(napi_env env);
const char *ProtocolVersionName(libwt::ProtocolVersion version)
{
    return version == libwt::ProtocolVersion::Draft14   ? "draft14"
           : version == libwt::ProtocolVersion::Draft07 ? "draft07"
                                                        : "draft02";
}

napi_value RequestValue(napi_env env, const libwt::Request &request)
{
    auto value = Object(env);
    Set(env, value, "authority", String(env, request.authority));
    Set(env, value, "path", String(env, request.path));
    Set(env, value, "origin", String(env, request.origin));
    Set(env, value, "peerAddress", String(env, request.peer_address));
    napi_value port;
    Check(env, napi_create_uint32(env, request.peer_port, &port));
    Set(env, value, "peerPort", port);
    return value;
}
bool Boolean(napi_env env, napi_value value)
{
    bool result;
    Check(env, napi_get_value_bool(env, value, &result));
    return result;
}
napi_value Object(napi_env env)
{
    napi_value result;
    Check(env, napi_create_object(env, &result));
    return result;
}
napi_value Undefined(napi_env env)
{
    napi_value result;
    Check(env, napi_get_undefined(env, &result));
    return result;
}
std::vector<napi_value> Args(napi_env env, napi_callback_info info, size_t count)
{
    std::vector<napi_value> result(count);
    size_t actual = count;
    Check(env, napi_get_cb_info(env, info, &actual, result.data(), nullptr, nullptr));
    if (actual != count)
        throw std::invalid_argument("Wrong argument count");
    return result;
}
napi_value Property(napi_env env, napi_value object, const char *name)
{
    napi_value result;
    Check(env, napi_get_named_property(env, object, name, &result));
    return result;
}
bool Has(napi_env env, napi_value object, const char *name)
{
    bool result;
    Check(env, napi_has_named_property(env, object, name, &result));
    return result;
}
std::string OptionalText(napi_env env, napi_value object, const char *name,
                         const std::string &fallback = {})
{
    return Has(env, object, name) ? Text(env, Property(env, object, name)) : fallback;
}
uint32_t OptionalUint(napi_env env, napi_value object, const char *name, uint32_t fallback)
{
    if (!Has(env, object, name))
        return fallback;
    napi_value value = Property(env, object, name);
    napi_valuetype type;
    Check(env, napi_typeof(env, value, &type));
    if (type != napi_number)
        throw std::invalid_argument(std::string(name) + " must be a number");
    double number;
    Check(env, napi_get_value_double(env, value, &number));
    if (!std::isfinite(number) || number < 0 || number > UINT32_MAX || std::floor(number) != number)
        throw std::invalid_argument(std::string(name) + " must be an unsigned 32-bit integer");
    return static_cast<uint32_t>(number);
}
Native *Unwrap(napi_env env, napi_value object)
{
    Native *result = nullptr;
    Check(env, napi_unwrap(env, object, reinterpret_cast<void **>(&result)));
    if (!result)
        throw std::invalid_argument("Invalid endpoint handle");
    return result;
}
void Finalize(napi_env, void *data, void *)
{
    delete static_cast<Native *>(data);
}
std::shared_ptr<SessionHandle> UnwrapSession(napi_env env, napi_value object)
{
    std::shared_ptr<SessionHandle> *result = nullptr;
    Check(env, napi_unwrap(env, object, reinterpret_cast<void **>(&result)));
    if (!result)
        throw std::invalid_argument("Invalid session handle");
    return *result;
}
void FinalizeSession(napi_env, void *data, void *)
{
    delete static_cast<std::shared_ptr<SessionHandle> *>(data);
}
napi_value WrapSession(napi_env env, const std::shared_ptr<SessionHandle> &handle)
{
    auto value = Object(env);
    auto pointer = std::make_unique<std::shared_ptr<SessionHandle>>(handle);
    Check(env, napi_wrap(env, value, pointer.get(), FinalizeSession, nullptr, nullptr));
    pointer.release();
    return value;
}

#define STREAM_FIELDS                                                                              \
    FIELD(streams_opened);                                                                         \
    FIELD(streams_accepted);                                                                       \
    FIELD(streams_rejected);                                                                       \
    FIELD(streams_closed);                                                                         \
    FIELD(active_streams);                                                                         \
    FIELD(stream_bytes_received);                                                                  \
    FIELD(stream_chunks_received);                                                                 \
    FIELD(stream_bytes_sent);                                                                      \
    FIELD(stream_sends);                                                                           \
    FIELD(stream_send_rejected_too_large);                                                         \
    FIELD(stream_send_rejected_queue_full);                                                        \
    FIELD(stream_send_rejected_closed);                                                            \
    FIELD(stream_send_errors);                                                                     \
    FIELD(stream_queued_bytes);
napi_value Stats(napi_env env, const libwt::EndpointStatistics &s)
{
    auto value = Object(env);
#define FIELD(name) SetBig(env, value, #name, s.name)
    FIELD(connections_accepted);
    FIELD(connections_rejected);
    FIELD(connections_connected);
    FIELD(connections_closed);
    FIELD(active_connections);
    FIELD(sessions_accepted);
    FIELD(sessions_rejected);
    FIELD(sessions_closed);
    FIELD(active_sessions);
    FIELD(datagrams_received);
    FIELD(bytes_received);
    FIELD(datagrams_ignored);
    FIELD(datagrams_sent);
    FIELD(bytes_sent);
    FIELD(send_rejected_too_large);
    FIELD(send_rejected_queue_full);
    FIELD(send_rejected_closed);
    FIELD(send_errors);
    FIELD(datagrams_acknowledged);
    FIELD(datagrams_lost);
    FIELD(datagrams_canceled);
    FIELD(callback_errors);
    FIELD(protocol_errors);
    FIELD(certificate_reloads);
    FIELD(certificate_reload_errors);
    STREAM_FIELDS
#undef FIELD
    return value;
}
napi_value SessionStatsValue(napi_env env, const libwt::SessionStatistics &s)
{
    auto value = Object(env);
#define FIELD(name) SetBig(env, value, #name, s.name)
    FIELD(datagrams_received);
    FIELD(bytes_received);
    FIELD(datagrams_sent);
    FIELD(bytes_sent);
    FIELD(send_rejected_too_large);
    FIELD(send_rejected_queue_full);
    FIELD(send_rejected_closed);
    FIELD(send_errors);
    FIELD(datagrams_acknowledged);
    FIELD(datagrams_lost);
    FIELD(datagrams_canceled);
    FIELD(callback_errors);
    STREAM_FIELDS
#undef FIELD
    return value;
}
napi_value StreamStatsValue(napi_env env, const libwt::StreamStatistics &s)
{
    auto value = Object(env);
#define FIELD(name) SetBig(env, value, #name, s.name)
    FIELD(bytes_received);
    FIELD(chunks_received);
    FIELD(bytes_sent);
    FIELD(sends);
    FIELD(send_rejected_too_large);
    FIELD(send_rejected_queue_full);
    FIELD(send_rejected_closed);
    FIELD(send_errors);
    FIELD(queued_bytes);
    FIELD(callback_errors);
#undef FIELD
    return value;
}
#undef STREAM_FIELDS
napi_value Transport(napi_env env, const libwt::TransportStatistics &s)
{
    auto value = Object(env);
    SetBool(env, value, "available", s.available);
#define FIELD(name) SetBig(env, value, #name, s.name)
    FIELD(rtt_us);
    FIELD(min_rtt_us);
    FIELD(max_rtt_us);
    FIELD(congestion_window_bytes);
    FIELD(path_mtu);
    FIELD(packets_sent);
    FIELD(packets_received);
    FIELD(suspected_lost_packets);
    FIELD(spurious_lost_packets);
    FIELD(udp_bytes_sent);
    FIELD(udp_bytes_received);
    FIELD(receive_dropped_packets);
    FIELD(receive_decryption_failures);
#undef FIELD
    return value;
}
std::shared_ptr<StreamHandle> UnwrapStream(napi_env env, napi_value object)
{
    std::shared_ptr<StreamHandle> *result = nullptr;
    Check(env, napi_unwrap(env, object, reinterpret_cast<void **>(&result)));
    if (!result)
        throw std::invalid_argument("Invalid stream handle");
    return *result;
}
void FinalizeStream(napi_env, void *data, void *)
{
    delete static_cast<std::shared_ptr<StreamHandle> *>(data);
}
napi_value WrapStream(napi_env env, const std::shared_ptr<StreamHandle> &handle)
{
    auto value = Object(env);
    auto pointer = std::make_unique<std::shared_ptr<StreamHandle>>(handle);
    Check(env, napi_wrap(env, value, pointer.get(), FinalizeStream, nullptr, nullptr));
    pointer.release();
    return value;
}
napi_value Optional(napi_env env, bool present, uint64_t value)
{
    napi_value result;
    if (!present)
    {
        Check(env, napi_get_null(env, &result));
        return result;
    }
    return Big(env, value);
}
// Static facts about a stream; `id` is null until MsQuic assigns it.
napi_value StreamInfo(napi_env env, const StreamHandle &handle)
{
    auto value = Object(env);
    const auto id = handle.stream->Id();
    Set(env, value, "id", Optional(env, id != UINT64_MAX, id));
    SetBig(env, value, "sessionId", handle.session_id);
    SetBool(env, value, "bidirectional", handle.stream->IsBidirectional());
    SetBool(env, value, "local", handle.stream->IsLocal());
    return value;
}
const char *ResultName(libwt::SendResult result)
{
    static const char *names[] = {"accepted", "too-large", "queue-full", "closed", "error"};
    return names[static_cast<unsigned>(result)];
}
napi_value Guard(napi_env env, const std::function<napi_value()> &run)
{
    try
    {
        return run();
    }
    catch (const std::exception &error)
    {
        napi_throw_error(env, nullptr, error.what());
        return nullptr;
    }
}
// Native stream callbacks only copy into the shared event queue; they never block.
void InstallData(Native *state, const std::shared_ptr<StreamHandle> &handle)
{
    handle->stream->SetDataHandler(
        [state, id = handle->bridge_id](libwt::Stream &stream, const uint8_t *data, size_t size)
        {
            bool pause = false;
            WakeOnExit wake{state};
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                auto found = state->streams.find(id);
                if (found == state->streams.end())
                    return;
                auto &handle = found->second;
                // Reliable bytes are never dropped, even past the soft bound.
                Event event{"stream-data", id, {}};
                event.data.assign(data, data + size);
                event.stream = handle;
                state->events.push_back(std::move(event));
                wake.armed = true;
                handle->buffered += size;
                if (handle->buffered > Native::StreamHigh && !handle->paused)
                    pause = handle->paused = true;
            }
            // MsQuic re-delivers unconsumed data once a handler is set again (Poll).
            if (pause)
                stream.SetDataHandler(nullptr);
        });
}
std::shared_ptr<StreamHandle> RegisterStream(Native *state, const libwt::StreamPtr &stream,
                                             uint64_t session_id, bool incoming)
{
    auto handle = std::make_shared<StreamHandle>();
    handle->stream = stream;
    handle->session_id = session_id;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        handle->bridge_id = state->next_stream++;
        state->streams.emplace(handle->bridge_id, handle);
        if (incoming)
            state->events.emplace_back("stream", handle->bridge_id, nullptr).stream = handle;
    }
    if (incoming)
        Wake(state);
    // Handlers are installed immediately so nothing is missed; native does not replay.
    stream->SetEventHandler(
        [state, id = handle->bridge_id](libwt::Stream &, const libwt::StreamEvent &event)
        {
            static const char *names[] = {"drain", "finish", "reset", "stop-sending",
                                          "stream-close"};
            WakeOnExit wake{state};
            std::lock_guard<std::mutex> lock(state->mutex);
            auto found = state->streams.find(id);
            if (found == state->streams.end())
                return;
            auto handle = found->second;
            if (event.type == libwt::StreamEventType::Drained)
            {
                if (handle->drain_queued)
                    return; // Coalesce; one pending notification covers any number.
                handle->drain_queued = true;
            }
            // Stream lifecycle events are never dropped: their number per stream is
            // small and streams are bounded by the native stream limits.
            Event queued{names[static_cast<unsigned>(event.type)], id, {}};
            queued.stream = handle;
            queued.code = event.error_code;
            state->events.push_back(std::move(queued));
            wake.armed = true;
            if (event.type == libwt::StreamEventType::Closed)
                state->streams.erase(found);
        });
    InstallData(state, handle);
    return handle;
}

// Fields of EndpointConfig and the bridge's datagram queue bound.
void ParseEndpoint(napi_env env, napi_value config_value, Native *native,
                   libwt::EndpointConfig &config)
{
    config.idle_timeout_ms =
        OptionalUint(env, config_value, "idleTimeoutMs", config.idle_timeout_ms);
    config.handshake_timeout_ms =
        OptionalUint(env, config_value, "handshakeTimeoutMs", config.handshake_timeout_ms);
    config.close_timeout_ms =
        OptionalUint(env, config_value, "closeTimeoutMs", config.close_timeout_ms);
    native->datagram_limit = OptionalUint(env, config_value, "maxPendingDatagrams", 1024);
    if (!native->datagram_limit || native->datagram_limit > 65536)
        throw std::invalid_argument("maxPendingDatagrams must be 1..65536");
    const auto bidirectional = OptionalUint(env, config_value, "maxIncomingBidirectionalStreams",
                                            config.max_incoming_bidirectional_streams);
    const auto unidirectional = OptionalUint(env, config_value, "maxIncomingUnidirectionalStreams",
                                             config.max_incoming_unidirectional_streams);
    if (bidirectional > UINT16_MAX)
        throw std::invalid_argument("maxIncomingBidirectionalStreams exceeds 65535");
    if (unidirectional > UINT16_MAX)
        throw std::invalid_argument("maxIncomingUnidirectionalStreams exceeds 65535");
    config.max_incoming_bidirectional_streams = static_cast<uint16_t>(bidirectional);
    config.max_incoming_unidirectional_streams = static_cast<uint16_t>(unidirectional);
    config.stream_send_queue_bytes =
        OptionalUint(env, config_value, "streamSendQueueBytes",
                     static_cast<uint32_t>(config.stream_send_queue_bytes));
    if (!config.stream_send_queue_bytes)
        throw std::invalid_argument("streamSendQueueBytes must be 1..4294967295");
    const auto level = OptionalText(env, config_value, "logLevel", "warning");
    if (level == "error")
        config.log_level = libwt::LogLevel::Error;
    else if (level == "warning")
        config.log_level = libwt::LogLevel::Warning;
    else if (level == "info")
        config.log_level = libwt::LogLevel::Info;
    else if (level == "debug")
        config.log_level = libwt::LogLevel::Debug;
    else
        throw std::invalid_argument("logLevel must be 'error', 'warning', 'info' or 'debug'");
}
napi_value ConfigObject(napi_env env, napi_callback_info info)
{
    auto config_value = Args(env, info, 1)[0];
    napi_valuetype type;
    Check(env, napi_typeof(env, config_value, &type));
    if (type != napi_object)
        throw std::invalid_argument("Configuration must be an object");
    return config_value;
}
napi_value WrapNative(napi_env env, std::unique_ptr<Native> native)
{
    auto object = Object(env);
    Check(env, napi_wrap(env, object, native.get(), Finalize, nullptr, nullptr));
    native.release();
    return object;
}
// The JavaScript bridge shared by Server and Client: sessions, streams, datagrams and logs
// become events in the native queue that JavaScript polls.
void Bridge(Native *state, libwt::EndpointConfig &config)
{
    config.on_session = [state](const libwt::SessionPtr &session)
    {
        auto handle = std::make_shared<SessionHandle>();
        handle->session = session;
        bool exposed = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->lifecycle_used + 2 <= state->lifecycle_limit)
            {
                state->sessions.emplace(session->Id(), Entry{handle});
                try
                {
                    state->events.emplace_back("session", session->Id(), handle);
                }
                catch (...)
                {
                    state->sessions.erase(session->Id());
                    throw;
                }
                state->lifecycle_used += 2;
                exposed = true;
            }
        }
        if (!exposed)
        {
            session->Close();
            return;
        }
        Wake(state);
        // Installed here, inside on_session, so no incoming stream is missed.
        session->SetStreamHandler(
            [state](libwt::Session &owner, const libwt::StreamPtr &stream)
            {
                const auto session_id = owner.Id();
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (!state->sessions.count(session_id))
                    {
                        // Not exposed to JavaScript (closing or never published).
                        stream->StopSending(0);
                        stream->Reset(0);
                        return;
                    }
                }
                RegisterStream(state, stream, session_id, true);
            });
        session->SetDrainHandler(
            [state](libwt::Session &owner)
            {
                WakeOnExit wake{state};
                std::lock_guard<std::mutex> lock(state->mutex);
                if (auto found = state->sessions.find(owner.Id()); found != state->sessions.end())
                {
                    state->events.emplace_back("draining", owner.Id(), found->second.handle);
                    wake.armed = true;
                }
            });
        session->SetDatagramHandler(
            [state, id = session->Id()](libwt::Session &, const uint8_t *data, size_t size)
            {
                WakeOnExit wake{state};
                std::lock_guard<std::mutex> lock(state->mutex);
                auto found = state->sessions.find(id);
                if (found == state->sessions.end())
                    return;
                if (state->queued_datagrams >= state->datagram_limit)
                {
                    ++state->dropped_datagrams;
                    ++found->second.handle->dropped_datagrams;
                    return;
                }
                Event event{"datagram", id, found->second.handle};
                if (size)
                    event.data.assign(data, data + size);
                state->events.push_back(std::move(event));
                ++state->queued_datagrams;
                wake.armed = true;
            });
    };
    config.on_close = [state](const libwt::SessionPtr &session, const libwt::SessionCloseInfo &info)
    {
        WakeOnExit wake{state};
        std::lock_guard<std::mutex> lock(state->mutex);
        auto found = state->sessions.find(session->Id());
        if (found == state->sessions.end())
            return;
        found->second.handle->closed = true;
        state->events.emplace_back("close", session->Id(), found->second.handle).close = info;
        state->sessions.erase(found);
        wake.armed = true;
    };
    config.on_log = [state](const libwt::LogRecord &record)
    {
        WakeOnExit wake{state};
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->queued_logs >= Native::LogLimit)
        {
            ++state->dropped_logs;
            return;
        }
        Event event{"log", 0, {}};
        event.record = record;
        state->events.push_back(std::move(event));
        ++state->queued_logs;
        wake.armed = true;
    };
}
napi_value Create(napi_env env, napi_callback_info info)
{
    return Guard(
        env,
        [&]
        {
            auto config_value = ConfigObject(env, info);
            auto native = std::make_unique<Native>();
            libwt::ServerConfig config;
            config.bind_address =
                OptionalText(env, config_value, "bindAddress", config.bind_address);
            const auto port = OptionalUint(env, config_value, "port", config.port);
            if (port > UINT16_MAX)
                throw std::invalid_argument("port exceeds 65535");
            config.port = static_cast<uint16_t>(port);
            config.certificate_file = OptionalText(env, config_value, "certificateFile");
            config.private_key_file = OptionalText(env, config_value, "privateKeyFile");
            config.max_connections = OptionalUint(env, config_value, "maxConnections", 1024);
            if (!config.max_connections || config.max_connections > 65536)
                throw std::invalid_argument("maxConnections must be 1..65536");
            ParseEndpoint(env, config_value, native.get(), config);
            native->lifecycle_limit = config.max_connections * 2 + 64;
            const auto path = OptionalText(env, config_value, "path", "/echo");
            const auto origin = OptionalText(env, config_value, "origin");
            const auto authority = OptionalText(env, config_value, "authority");
            config.on_request = [path, origin, authority](const libwt::Request &request)
            {
                return request.path == path && (origin.empty() || request.origin == origin) &&
                       (authority.empty() || request.authority == authority);
            };
            Bridge(native.get(), config);
            native->server = std::make_unique<libwt::Server>(std::move(config));
            return WrapNative(env, std::move(native));
        });
}
using Hash = std::array<uint8_t, 32>;
// serverCertificateHashes, as the browser's WebTransportHash list: sha-256 values given as
// 32 bytes or 64 hexadecimal characters.
std::vector<Hash> CertificateHashes(napi_env env, napi_value config_value)
{
    std::vector<Hash> result;
    if (!Has(env, config_value, "serverCertificateHashes"))
        return result;
    const auto list = Property(env, config_value, "serverCertificateHashes");
    bool array;
    Check(env, napi_is_array(env, list, &array));
    if (!array)
        throw std::invalid_argument("serverCertificateHashes must be an array");
    uint32_t length;
    Check(env, napi_get_array_length(env, list, &length));
    for (uint32_t i = 0; i < length; ++i)
    {
        napi_value entry, value;
        Check(env, napi_get_element(env, list, i, &entry));
        napi_valuetype type;
        Check(env, napi_typeof(env, entry, &type));
        if (type != napi_object || OptionalText(env, entry, "algorithm") != "sha-256" ||
            !Has(env, entry, "value"))
            throw std::invalid_argument(
                "serverCertificateHashes entries must be { algorithm: 'sha-256', value }");
        value = Property(env, entry, "value");
        Hash hash{};
        Check(env, napi_typeof(env, value, &type));
        bool typed = false, dataview = false, buffer = false;
        Check(env, napi_is_typedarray(env, value, &typed));
        Check(env, napi_is_dataview(env, value, &dataview));
        Check(env, napi_is_arraybuffer(env, value, &buffer));
        void *data = nullptr;
        size_t size = 0;
        napi_value backing;
        size_t offset;
        if (type == napi_string)
        {
            const auto text = Text(env, value);
            if (text.size() != 64 ||
                text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
                throw std::invalid_argument("A certificate hash string must be 64 hex digits");
            for (size_t j = 0; j < hash.size(); ++j)
                hash[j] = static_cast<uint8_t>(std::stoul(text.substr(j * 2, 2), nullptr, 16));
        }
        else if (typed || dataview || buffer)
        {
            if (typed)
            {
                static const size_t element[] = {1, 1, 1, 2, 2, 4, 4, 4, 8, 8, 8};
                napi_typedarray_type kind;
                Check(env, napi_get_typedarray_info(env, value, &kind, &size, &data, &backing,
                                                    &offset));
                size *= static_cast<size_t>(kind) < std::size(element) ? element[kind] : 0;
            }
            else if (dataview)
                Check(env, napi_get_dataview_info(env, value, &size, &data, &backing, &offset));
            else
                Check(env, napi_get_arraybuffer_info(env, value, &data, &size));
            if (size != hash.size())
                throw std::invalid_argument("A certificate hash must be 32 bytes");
            std::memcpy(hash.data(), data, size);
        }
        else
            throw std::invalid_argument("A certificate hash must be bytes or a hex string");
        result.push_back(hash);
    }
    if (result.empty())
        throw std::invalid_argument("serverCertificateHashes must not be empty");
    return result;
}
napi_value CreateClient(napi_env env, napi_callback_info info)
{
    return Guard(
        env,
        [&]
        {
            auto config_value = ConfigObject(env, info);
            auto native = std::make_unique<Native>();
            libwt::ClientConfig config;
            if (!Has(env, config_value, "url"))
                throw std::invalid_argument("url is required");
            config.url = OptionalText(env, config_value, "url");
            config.origin = OptionalText(env, config_value, "origin");
            ParseEndpoint(env, config_value, native.get(), config);
            native->lifecycle_limit = 2 + 64;
            if (auto hashes = CertificateHashes(env, config_value); !hashes.empty())
                config.verify_certificate = [hashes](const uint8_t *der, size_t size)
                {
                    Hash digest{};
                    unsigned digest_size = 0;
                    if (!EVP_Digest(der, size, digest.data(), &digest_size, EVP_sha256(),
                                    nullptr) ||
                        digest_size != digest.size())
                        return false;
                    return std::find(hashes.begin(), hashes.end(), digest) != hashes.end();
                };
            Native *state = native.get();
            config.on_failure = [state](const std::string &reason)
            {
                WakeOnExit wake{state};
                std::lock_guard<std::mutex> lock(state->mutex);
                Event event{"failure", 0, {}};
                event.record = libwt::LogRecord{libwt::LogLevel::Error, reason, std::nullopt};
                state->events.push_back(std::move(event));
                ++state->lifecycle_used; // Released by Poll like other lifecycle events.
                wake.armed = true;
            };
            Bridge(state, config);
            native->client = std::make_unique<libwt::Client>(std::move(config));
            return WrapNative(env, std::move(native));
        });
}
// The threadsafe function calls the JavaScript poll function and, while referenced, keeps
// the event loop alive. It lives until Stop() and is reused by a repeated start or connect;
// returns whether it was created.
bool Attach(napi_env env, Native *state, napi_value poll, bool ref)
{
    const bool created = !state->tsfn;
    if (created)
    {
        Check(env, napi_create_threadsafe_function(env, poll, nullptr, String(env, "libwt"), 1, 1,
                                                   nullptr, nullptr, nullptr, CallPoll,
                                                   &state->tsfn));
        state->hook_env = env;
        Check(env, napi_add_env_cleanup_hook(env, CleanupHook, state));
    }
    Check(env, ref ? napi_ref_threadsafe_function(env, state->tsfn)
                   : napi_unref_threadsafe_function(env, state->tsfn));
    return created;
}
napi_value Ref(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 2);
                     auto *state = Unwrap(env, args[0]);
                     if (state->tsfn)
                         Check(env, Boolean(env, args[1])
                                        ? napi_ref_threadsafe_function(env, state->tsfn)
                                        : napi_unref_threadsafe_function(env, state->tsfn));
                     return Undefined(env);
                 });
}
napi_value Connect(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 2);
                     auto *state = Unwrap(env, args[0]);
                     std::string error;
                     if (!state->client)
                         throw std::runtime_error("Not a client");
                     const bool created = Attach(env, state, args[1], true);
                     if (!state->client->Connect(error))
                     {
                         if (created)
                             state->Release();
                         throw std::runtime_error(error);
                     }
                     return Undefined(env);
                 });
}
napi_value Start(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 3);
                     auto *state = Unwrap(env, args[0]);
                     std::string error;
                     if (!state->server)
                         throw std::runtime_error("Not a server");
                     const bool created = Attach(env, state, args[1], Boolean(env, args[2]));
                     if (!state->server->Start(error))
                     {
                         if (created)
                             state->Release();
                         throw std::runtime_error(error);
                     }
                     return Undefined(env);
                 });
}
napi_value Stop(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     Unwrap(env, args[0])->Stop();
                     return Undefined(env);
                 });
}
// Shutdown waits up to the timeout for sessions to end, so it runs on the thread pool: the
// event loop keeps delivering events (sessions can react to the drain) and `done` is called
// on the JavaScript thread afterwards.
struct ShutdownWork
{
    napi_async_work work = nullptr;
    napi_ref done = nullptr;
    Native *state;
    uint32_t timeout, code;
    std::string reason;
};
void ExecuteShutdown(napi_env, void *data)
{
    auto *work = static_cast<ShutdownWork *>(data);
    work->state->server->Shutdown(work->timeout, work->code, work->reason);
}
void CompleteShutdown(napi_env env, napi_status, void *data)
{
    std::unique_ptr<ShutdownWork> work(static_cast<ShutdownWork *>(data));
    work->state->Stop();
    napi_value done, undefined;
    if (napi_get_reference_value(env, work->done, &done) == napi_ok &&
        napi_get_undefined(env, &undefined) == napi_ok)
        napi_call_function(env, undefined, done, 0, nullptr, nullptr);
    napi_delete_reference(env, work->done);
    napi_delete_async_work(env, work->work);
}
napi_value Shutdown(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 5);
                     auto work = std::make_unique<ShutdownWork>();
                     work->state = Unwrap(env, args[0]);
                     if (!work->state->server)
                         throw std::runtime_error("Not a server");
                     Check(env, napi_get_value_uint32(env, args[1], &work->timeout));
                     Check(env, napi_get_value_uint32(env, args[2], &work->code));
                     work->reason = Text(env, args[3]);
                     Check(env, napi_create_reference(env, args[4], 1, &work->done));
                     napi_value name = String(env, "libwt shutdown");
                     if (napi_create_async_work(env, nullptr, name, ExecuteShutdown,
                                                CompleteShutdown, work.get(),
                                                &work->work) != napi_ok ||
                         napi_queue_async_work(env, work->work) != napi_ok)
                     {
                         napi_delete_reference(env, work->done);
                         throw std::runtime_error("Could not start shutdown");
                     }
                     work.release();
                     return Undefined(env);
                 });
}
napi_value Reload(napi_env env, napi_callback_info info)
{
    return Guard(
        env,
        [&]
        {
            auto args = Args(env, info, 3);
            std::string error;
            auto *state = Unwrap(env, args[0]);
            if (!state->server)
                throw std::runtime_error("Not a server");
            if (!state->server->ReloadCertificate(Text(env, args[1]), Text(env, args[2]), error))
                throw std::runtime_error(error);
            return Undefined(env);
        });
}
napi_value Poll(napi_env env, napi_callback_info info)
{
    return Guard(
        env,
        [&]
        {
            auto args = Args(env, info, 1);
            auto *state = Unwrap(env, args[0]);
            std::deque<Event> events;
            std::vector<std::shared_ptr<StreamHandle>> resume;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->wake_pending = false; // Before the swap: later events wake again.
                events.swap(state->events);
                for (const auto &event : events)
                {
                    if (event.type == "datagram")
                        --state->queued_datagrams;
                    else if (event.type == "log")
                        --state->queued_logs;
                    else if (event.stream) // Stream events are not lifecycle-limited.
                    {
                        if (event.type == "stream-data")
                            event.stream->buffered -= event.data.size();
                        else if (event.type == "drain")
                            event.stream->drain_queued = false;
                    }
                    else
                        --state->lifecycle_used;
                }
                for (auto &entry : state->streams)
                    if (entry.second->paused && !entry.second->hold &&
                        entry.second->buffered <= Native::StreamLow)
                    {
                        entry.second->paused = false;
                        resume.push_back(entry.second);
                    }
            }
            for (const auto &handle : resume)
                InstallData(state, handle);
            napi_value array;
            Check(env, napi_create_array_with_length(env, events.size(), &array));
            uint32_t index = 0;
            for (const auto &event : events)
            {
                auto item = Object(env);
                Set(env, item, "type", String(env, event.type));
                if (event.type == "failure")
                    Set(env, item, "message", String(env, event.record->message));
                else if (event.type == "log")
                {
                    const auto &record = *event.record;
                    static constexpr const char *levels[] = {"error", "warning", "info", "debug"};
                    Set(env, item, "level", String(env, levels[static_cast<int>(record.level)]));
                    Set(env, item, "message", String(env, record.message));
                    if (record.session_id)
                        SetBig(env, item, "sessionId", *record.session_id);
                }
                else
                {
                    SetBig(env, item, "id", event.id);
                    if (event.stream)
                    {
                        if (event.type == "stream")
                        {
                            Set(env, item, "handle", WrapStream(env, event.stream));
                            Set(env, item, "info", StreamInfo(env, *event.stream));
                        }
                        if (event.code)
                        {
                            napi_value code;
                            Check(env, napi_create_uint32(env, *event.code, &code));
                            Set(env, item, "code", code);
                        }
                    }
                    if (event.close)
                    {
                        static constexpr const char *causes[] = {
                            "local",           "peer",           "peer-stream-ended",
                            "idle-timeout",    "connection-lost", "protocol-error",
                            "endpoint-stopped"};
                        auto close = Object(env);
                        Set(env, close, "cause", String(env, causes[size_t(event.close->cause)]));
                        napi_value code;
                        Check(env, napi_create_uint32(env, event.close->code, &code));
                        Set(env, close, "closeCode", code);
                        Set(env, close, "reason", String(env, event.close->reason));
                        if (event.close->transport_error)
                            SetBig(env, close, "transportError", *event.close->transport_error);
                        Set(env, item, "info", close);
                    }
                    if (event.type == "datagram" || event.type == "stream-data")
                    {
                        napi_value buffer;
                        void *copied;
                        Check(env, napi_create_buffer_copy(env, event.data.size(),
                                                           event.data.empty() ? nullptr
                                                                              : event.data.data(),
                                                           &copied, &buffer));
                        Set(env, item, "data", buffer);
                    }
                    if (event.type == "session")
                    {
                        Set(env, item, "handle", WrapSession(env, event.handle));
                        Set(env, item, "request",
                            RequestValue(env, event.handle->session->GetRequest()));
                        Set(env, item, "protocolVersion",
                            String(env, ProtocolVersionName(
                                            event.handle->session->GetProtocolVersion())));
                    }
                }
                Check(env, napi_set_element(env, array, index++, item));
            }
            return array;
        });
}
napi_value Send(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 2);
                     auto handle = UnwrapSession(env, args[0]);
                     bool is_buffer;
                     Check(env, napi_is_buffer(env, args[1], &is_buffer));
                     if (!is_buffer)
                         throw std::invalid_argument("Datagram must be a Buffer");
                     void *data;
                     size_t size;
                     Check(env, napi_get_buffer_info(env, args[1], &data, &size));
                     return String(env, ResultName(handle->session->SendDatagram(data, size)));
                 });
}
napi_value MaxDatagramSize(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     auto handle = UnwrapSession(env, args[0]);
                     napi_value result;
                     Check(env, napi_create_double(
                                    env, static_cast<double>(handle->session->MaxDatagramSize()),
                                    &result));
                     return result;
                 });
}
napi_value Close(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 3);
                     auto handle = UnwrapSession(env, args[0]);
                     uint32_t code;
                     Check(env, napi_get_value_uint32(env, args[1], &code));
                     if (!handle->closed)
                         handle->session->Close(code, Text(env, args[2]));
                     return Undefined(env);
                 });
}
napi_value Drain(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     UnwrapSession(env, Args(env, info, 1)[0])->session->Drain();
                     return Undefined(env);
                 });
}
napi_value OpenStream(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 3);
                     auto handle = UnwrapSession(env, args[0]);
                     bool bidirectional;
                     Check(env, napi_get_value_bool(env, args[1], &bidirectional));
                     auto *state = Unwrap(env, args[2]);
                     auto stream = bidirectional ? handle->session->OpenBidirectionalStream()
                                                 : handle->session->OpenUnidirectionalStream();
                     napi_value result;
                     if (!stream)
                     {
                         Check(env, napi_get_null(env, &result));
                         return result;
                     }
                     auto stream_handle =
                         RegisterStream(state, stream, handle->session->Id(), false);
                     result = Object(env);
                     Set(env, result, "handle", WrapStream(env, stream_handle));
                     Set(env, result, "info", StreamInfo(env, *stream_handle));
                     SetBig(env, result, "id", stream_handle->bridge_id);
                     return result;
                 });
}
napi_value StreamSend(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 3);
                     auto handle = UnwrapStream(env, args[0]);
                     bool is_buffer;
                     Check(env, napi_is_buffer(env, args[1], &is_buffer));
                     if (!is_buffer)
                         throw std::invalid_argument("Stream data must be a Buffer");
                     void *data;
                     size_t size;
                     Check(env, napi_get_buffer_info(env, args[1], &data, &size));
                     bool fin;
                     Check(env, napi_get_value_bool(env, args[2], &fin));
                     return String(env, ResultName(handle->stream->Send(data, size, fin)));
                 });
}
napi_value StreamAction(napi_env env, napi_callback_info info)
{
    // (handle, action, code): 0 finish, 1 reset, 2 stopSending.
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 3);
                     auto handle = UnwrapStream(env, args[0]);
                     uint32_t action, code;
                     Check(env, napi_get_value_uint32(env, args[1], &action));
                     Check(env, napi_get_value_uint32(env, args[2], &code));
                     if (action == 0)
                         return String(env, ResultName(handle->stream->Finish()));
                     if (action == 1)
                         handle->stream->Reset(code);
                     else
                         handle->stream->StopSending(code);
                     return Undefined(env);
                 });
}
// (stream, hold, endpoint): keeps the stream paused while JavaScript's reader is full, or
// lets receive resume (at once if little is queued, otherwise at the next Poll).
napi_value StreamPause(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 3);
                     auto handle = UnwrapStream(env, args[0]);
                     bool hold;
                     Check(env, napi_get_value_bool(env, args[1], &hold));
                     auto *state = Unwrap(env, args[2]);
                     bool pause = false, resume = false;
                     {
                         std::lock_guard<std::mutex> lock(state->mutex);
                         handle->hold = hold;
                         if (hold && !handle->paused)
                             pause = handle->paused = true;
                         else if (!hold && handle->paused && handle->buffered <= Native::StreamLow)
                         {
                             handle->paused = false;
                             resume = true;
                         }
                     }
                     if (pause)
                         handle->stream->SetDataHandler(nullptr);
                     else if (resume)
                         InstallData(state, handle);
                     return Undefined(env);
                 });
}
napi_value StreamStats(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     return StreamStatsValue(env,
                                             UnwrapStream(env, args[0])->stream->GetStatistics());
                 });
}
napi_value StreamId(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     const auto id = UnwrapStream(env, args[0])->stream->Id();
                     return Optional(env, id != UINT64_MAX, id);
                 });
}
napi_value StreamPriority(napi_env env, napi_callback_info info)
{
    // (stream, priority 0..65535)
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 2);
                     uint32_t priority;
                     Check(env, napi_get_value_uint32(env, args[1], &priority));
                     UnwrapStream(env, args[0])->stream->SetPriority(priority);
                     return Undefined(env);
                 });
}
napi_value ServerStats(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     auto *state = Unwrap(env, args[0]);
                     auto value = Stats(env, state->Statistics());
                     {
                         std::lock_guard<std::mutex> lock(state->mutex);
                         SetBig(env, value, "bridge_dropped_datagrams", state->dropped_datagrams);
                         SetBig(env, value, "bridge_dropped_logs", state->dropped_logs);
                     }
                     return value;
                 });
}
napi_value SessionStats(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     auto handle = UnwrapSession(env, args[0]);
                     auto value = SessionStatsValue(env, handle->session->GetStatistics());
                     SetBig(env, value, "bridge_dropped_datagrams", handle->dropped_datagrams);
                     return value;
                 });
}
napi_value TransportStats(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     auto handle = UnwrapSession(env, args[0]);
                     return Transport(env, handle->closed
                                               ? libwt::TransportStatistics{}
                                               : handle->session->GetTransportStatistics());
                 });
}
napi_value SessionClosed(napi_env env, napi_callback_info info)
{
    return Guard(env,
                 [&]
                 {
                     auto args = Args(env, info, 1);
                     napi_value value;
                     Check(env, napi_get_boolean(env, UnwrapSession(env, args[0])->closed, &value));
                     return value;
                 });
}
napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor methods[] = {
        {"create", nullptr, Create, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"createClient", nullptr, CreateClient, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"connect", nullptr, Connect, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stop", nullptr, Stop, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"shutdown", nullptr, Shutdown, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"drain", nullptr, Drain, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"reload", nullptr, Reload, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"ref", nullptr, Ref, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"poll", nullptr, Poll, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"send", nullptr, Send, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"maxDatagramSize", nullptr, MaxDatagramSize, nullptr, nullptr, nullptr, napi_default,
         nullptr},
        {"close", nullptr, Close, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"statistics", nullptr, ServerStats, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"sessionStatistics", nullptr, SessionStats, nullptr, nullptr, nullptr, napi_default,
         nullptr},
        {"transportStatistics", nullptr, TransportStats, nullptr, nullptr, nullptr, napi_default,
         nullptr},
        {"sessionClosed", nullptr, SessionClosed, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"openStream", nullptr, OpenStream, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"streamSend", nullptr, StreamSend, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"streamAction", nullptr, StreamAction, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"streamPause", nullptr, StreamPause, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"streamStatistics", nullptr, StreamStats, nullptr, nullptr, nullptr, napi_default,
         nullptr},
        {"streamPriority", nullptr, StreamPriority, nullptr, nullptr, nullptr, napi_default,
         nullptr},
        {"streamId", nullptr, StreamId, nullptr, nullptr, nullptr, napi_default, nullptr}};
    Check(env, napi_define_properties(env, exports, sizeof(methods) / sizeof(methods[0]), methods));
    return exports;
}
} // namespace
NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
