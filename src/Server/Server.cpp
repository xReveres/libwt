#include "ServerImpl.hpp"
#include <arpa/inet.h>
#include <chrono>

namespace libwt
{
using namespace detail;

HQUIC Server::Impl::CreateConfiguration(const std::string &cert, const std::string &key,
                                        std::string &error)
{
    auto settings = Settings();
    settings.ServerResumptionLevel = QUIC_SERVER_NO_RESUME;
    settings.IsSet.ServerResumptionLevel = TRUE;
    QUIC_BUFFER alpn{2, reinterpret_cast<uint8_t *>(const_cast<char *>("h3"))};
    HQUIC candidate = nullptr;
    auto status = api->ConfigurationOpen(registration, &alpn, 1, &settings, sizeof(settings),
                                         nullptr, &candidate);
    if (QUIC_SUCCEEDED(status))
    {
        QUIC_CERTIFICATE_FILE files{key.c_str(), cert.c_str()};
        QUIC_CREDENTIAL_CONFIG credentials{};
        credentials.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
        credentials.CertificateFile = &files;
        status = api->ConfigurationLoadCredential(candidate, &credentials);
    }
    if (QUIC_FAILED(status))
    {
        if (candidate)
            api->ConfigurationClose(candidate);
        error = "MsQuic TLS configuration failed: " + std::to_string(status);
        return nullptr;
    }
    return candidate;
}

QUIC_STATUS QUIC_API Server::Impl::ListenerCallback(HQUIC, void *context,
                                                    QUIC_LISTENER_EVENT *event)
{
    auto &server = *static_cast<Impl *>(context);
    if (event->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION)
        return QUIC_STATUS_SUCCESS;
    try
    {
        auto connection = std::make_shared<Connection>(server, event->NEW_CONNECTION.Connection);
        const auto *address = event->NEW_CONNECTION.Info->RemoteAddress;
        char ip[INET6_ADDRSTRLEN]{};
        if (QuicAddrGetFamily(address) == QUIC_ADDRESS_FAMILY_INET)
            inet_ntop(AF_INET, &address->Ipv4.sin_addr, ip, sizeof(ip));
        else
            inet_ntop(AF_INET6, &address->Ipv6.sin6_addr, ip, sizeof(ip));
        connection->request.peer_address = ip;
        connection->request.peer_port = QuicAddrGetPort(address);
        {
            std::lock_guard<std::mutex> lock(server.connections_mutex);
            if (!server.accepting || server.connections.size() >= server.config.max_connections)
            {
                ++server.counters->connections_rejected;
                return QUIC_STATUS_CONNECTION_REFUSED;
            }
            server.connections.emplace(connection->handle, connection);
            ++server.counters->connections_accepted;
            ++server.counters->active_connections;
        }
        server.api->SetCallbackHandler(
            connection->handle, reinterpret_cast<void *>(Connection::Callback), connection.get());
        QUIC_STATUS status;
        {
            std::lock_guard<std::mutex> lock(server.configuration_mutex);
            status =
                server.api->ConnectionSetConfiguration(connection->handle, server.configuration);
        }
        if (QUIC_FAILED(status))
            connection->Shutdown(H3GeneralError);
        return QUIC_STATUS_SUCCESS;
    }
    catch (...)
    {
        return QUIC_STATUS_OUT_OF_MEMORY;
    }
}

void Server::Impl::Stop()
{
    {
        std::lock_guard<std::mutex> lock(connections_mutex);
        accepting = false;
    }
    if (listener)
    {
        api->ListenerStop(listener);
        api->ListenerClose(listener);
        listener = nullptr;
        Log(LogLevel::Info, "listener stopped");
    }
    Close();
}
void Server::Impl::Shutdown(uint32_t timeout_ms, uint32_t code, std::string reason)
{
    const auto drained = [this](uint32_t ms)
    {
        std::unique_lock<std::mutex> lock(connections_mutex);
        return connections_changed.wait_for(lock, std::chrono::milliseconds(ms),
                                            [this] { return connections.empty(); });
    };
    {
        std::lock_guard<std::mutex> lock(connections_mutex);
        accepting = false;
    }
    if (listener)
        api->ListenerStop(listener);
    reason.resize(Utf8Prefix(reason, MaxCloseReasonBytes));
    for (auto &connection : Snapshot())
        connection->GoAway();
    if (!drained(timeout_ms))
    {
        for (auto &connection : Snapshot())
            connection->EndSession(code, reason);
        drained(Config().close_timeout_ms);
    }
    Stop();
}
Server::Server(ServerConfig config) : impl_(std::make_unique<Impl>(std::move(config)))
{
}
Server::~Server()
{
    Stop();
}
void Server::Stop()
{
    impl_->Stop();
}
void Server::Shutdown(uint32_t timeout_ms, uint32_t code, std::string_view reason)
{
    impl_->Shutdown(timeout_ms, code, std::string(reason));
}
EndpointStatistics Server::GetStatistics() const
{
    return impl_->counters->Snapshot();
}

bool Server::Start(std::string &error)
{
    auto &s = *impl_;
    if (s.listener)
    {
        error.clear();
        return true;
    }
    error.clear();
    if (s.config.certificate_file.empty() || s.config.private_key_file.empty() ||
        !s.config.max_connections || !s.config.stream_send_queue_bytes)
    {
        error = "Certificate, private key, a positive connection limit and stream send queue "
                "are required";
        s.Log(LogLevel::Error, error);
        return false;
    }
    QUIC_ADDR address{};
    if (!QuicAddrFromString(s.config.bind_address.c_str(), s.config.port, &address))
    {
        error = "Invalid bind address";
        s.Log(LogLevel::Error, error);
        return false;
    }
    // "::" listens dual-stack: MsQuic serves IPv4 clients only from an unspecified-family
    // wildcard (a plain AF_INET6 wildcard fails their handshakes).
    if (QuicAddrGetFamily(&address) == QUIC_ADDRESS_FAMILY_INET6 && QuicAddrIsWildCard(&address))
        QuicAddrSetFamily(&address, QUIC_ADDRESS_FAMILY_UNSPEC);
    if (s.Open(error))
        s.configuration =
            s.CreateConfiguration(s.config.certificate_file, s.config.private_key_file, error);
    if (!s.configuration)
    {
        s.Stop();
        s.Log(LogLevel::Error, error);
        return false;
    }
    auto status = s.api->ListenerOpen(s.registration, Impl::ListenerCallback, &s, &s.listener);
    if (QUIC_SUCCEEDED(status))
    {
        {
            std::lock_guard<std::mutex> lock(s.connections_mutex);
            s.accepting = true;
        }
        QUIC_BUFFER alpn{2, reinterpret_cast<uint8_t *>(const_cast<char *>("h3"))};
        status = s.api->ListenerStart(s.listener, &alpn, 1, &address);
    }
    if (QUIC_FAILED(status))
    {
        error = "MsQuic listener failed: " + std::to_string(status);
        s.Stop();
        s.Log(LogLevel::Error, error);
        return false;
    }
    s.Log(LogLevel::Info, "listener started", {}, s.config.port);
    error.clear();
    return true;
}

bool Server::ReloadCertificate(const std::string &cert, const std::string &key, std::string &error)
{
    auto &s = *impl_;
    if (!s.listener)
    {
        ++s.counters->certificate_reload_errors;
        error = "Server is not running";
        s.Log(LogLevel::Error, error);
        return false;
    }
    HQUIC next = s.CreateConfiguration(cert, key, error);
    if (!next)
    {
        ++s.counters->certificate_reload_errors;
        s.Log(LogLevel::Error, error);
        return false;
    }
    HQUIC previous;
    {
        std::lock_guard<std::mutex> lock(s.configuration_mutex);
        previous = std::exchange(s.configuration, next);
    }
    s.api->ConfigurationClose(previous);
    ++s.counters->certificate_reloads;
    s.config.certificate_file = cert;
    s.config.private_key_file = key;
    error.clear();
    return true;
}
} // namespace libwt
