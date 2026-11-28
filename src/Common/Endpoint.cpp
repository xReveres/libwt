#include "Endpoint.hpp"
#include <algorithm>

namespace libwt::detail
{
void Endpoint::Log(LogLevel level, std::string_view message, std::optional<uint64_t> session_id,
                   std::optional<uint64_t> error_code) noexcept
{
    const auto &config = Config();
    const auto &on_log = config.on_log;
    if (!on_log || level > config.log_level)
        return;
    try
    {
        LogRecord record{level, std::string(message), session_id};
        if (error_code)
            record.message += ": " + std::to_string(*error_code);
        on_log(record);
    }
    catch (...)
    {
        ++counters->callback_errors;
    }
}

QUIC_SETTINGS Endpoint::Settings() const
{
    const auto &config = Config();
    QUIC_SETTINGS settings{};
    settings.IdleTimeoutMs = config.idle_timeout_ms;
    settings.IsSet.IdleTimeoutMs = TRUE;
    settings.HandshakeIdleTimeoutMs = config.handshake_timeout_ms;
    settings.IsSet.HandshakeIdleTimeoutMs = TRUE;
    // One CONNECT stream (a server accepts it; a client gains nothing from the slot);
    // three HTTP/3 control/QPACK streams.
    settings.PeerBidiStreamCount =
        static_cast<uint16_t>(std::min(65535u, config.max_incoming_bidirectional_streams + 1u));
    settings.IsSet.PeerBidiStreamCount = TRUE;
    settings.PeerUnidiStreamCount =
        static_cast<uint16_t>(std::min(65535u, config.max_incoming_unidirectional_streams + 3u));
    settings.IsSet.PeerUnidiStreamCount = TRUE;
    settings.DatagramReceiveEnabled = TRUE;
    settings.IsSet.DatagramReceiveEnabled = TRUE;
    settings.MigrationEnabled = FALSE;
    settings.IsSet.MigrationEnabled = TRUE;
    settings.ConnFlowControlWindow = ConnectionFlowControlWindowBytes;
    settings.IsSet.ConnFlowControlWindow = TRUE;
    settings.StreamRecvWindowDefault = StreamReceiveWindowBytes;
    settings.IsSet.StreamRecvWindowDefault = TRUE;
    return settings;
}

bool Endpoint::Open(std::string &error)
{
    auto status = MsQuicOpen2(&api);
    if (QUIC_FAILED(status))
    {
        api = nullptr;
        error = "MsQuicOpen2 failed: " + std::to_string(status);
        return false;
    }
    QUIC_REGISTRATION_CONFIG config{"libwt", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
    status = api->RegistrationOpen(&config, &registration);
    if (QUIC_FAILED(status))
    {
        registration = nullptr;
        error = "MsQuic registration failed: " + std::to_string(status);
        Close();
        return false;
    }
    return true;
}

std::vector<std::shared_ptr<Endpoint::Connection>> Endpoint::Snapshot()
{
    std::vector<std::shared_ptr<Connection>> active;
    std::lock_guard<std::mutex> lock(connections_mutex);
    for (auto &entry : connections)
        active.push_back(entry.second);
    return active;
}

void Endpoint::Drain()
{
    auto active = Snapshot();
    for (auto &connection : active)
    {
        {
            std::lock_guard<std::mutex> lock(connection->send_mutex);
            connection->Cause(SessionCloseCause::EndpointStopped);
        }
        connection->Shutdown(H3NoError);
    }
    {
        std::unique_lock<std::mutex> lock(connections_mutex);
        connections_changed.wait(lock, [this] { return connections.empty(); });
    }
}

void Endpoint::Close()
{
    Drain();
    if (configuration)
    {
        api->ConfigurationClose(configuration);
        configuration = nullptr;
    }
    if (registration)
    {
        api->RegistrationClose(registration);
        registration = nullptr;
    }
    if (api)
    {
        MsQuicClose(api);
        api = nullptr;
    }
}
} // namespace libwt::detail
