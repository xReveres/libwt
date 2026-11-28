#include "Endpoint.hpp"
#include <libwt/Client.hpp>
#include <map>
#include <optional>
#include <tuple>

namespace libwt
{
using namespace detail;

namespace
{
// MsQuic API, registration and client configuration (which loads the system CA store,
// ~600 KB) shared by every Client whose MsQuic-relevant settings are equal.
struct Shared
{
    const QUIC_API_TABLE *api = nullptr;
    HQUIC registration = nullptr;
    HQUIC configuration = nullptr;
    ~Shared()
    {
        if (configuration)
            api->ConfigurationClose(configuration);
        if (registration)
            api->RegistrationClose(registration);
        if (api)
            MsQuicClose(api);
    }
};

// idle_timeout_ms, handshake_timeout_ms, max_incoming_bidirectional/unidirectional_streams
// and whether verify_certificate is set: everything the configuration is built from.
using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, bool>;
std::mutex shared_mutex;
std::map<Key, std::weak_ptr<Shared>> shared_cache;
} // namespace

struct Client::Impl : detail::Endpoint
{
    ClientConfig config;
    std::shared_ptr<Shared> shared;

    explicit Impl(ClientConfig value) : config(std::move(value)) {}
    ~Impl() override { Close(); }
    // Only this client's connections; the shared MsQuic state outlives it if others use it.
    void Close()
    {
        Drain();
        api = nullptr;
        registration = nullptr;
        configuration = nullptr;
        shared.reset();
    }
    bool Acquire(std::string &error);
    const EndpointConfig &Config() const override { return config; }
    bool VerifyCertificate(const uint8_t *der, size_t size) override
    {
        return config.verify_certificate && config.verify_certificate(der, size);
    }
    void OnFailure(const std::string &reason) override
    {
        if (!config.on_failure)
            return;
        try
        {
            config.on_failure(reason);
        }
        catch (...)
        {
            ++counters->callback_errors;
        }
    }
};

namespace
{
struct Url
{
    std::string host, authority, path;
    uint16_t port = 443;
};

// https://host[:port][/path], host may be a bracketed IPv6 literal.
std::optional<Url> ParseUrl(const std::string &text)
{
    const std::string scheme = "https://";
    if (text.compare(0, scheme.size(), scheme) != 0)
        return std::nullopt;
    Url url;
    const auto start = scheme.size();
    const auto slash = text.find_first_of("/?#", start);
    url.authority = text.substr(start, slash == std::string::npos ? slash : slash - start);
    url.path = slash == std::string::npos ? "/" : text.substr(slash);
    if (url.path[0] != '/' || url.path.find('#') != std::string::npos)
        return std::nullopt;
    auto colon = url.authority.rfind(':');
    if (!url.authority.empty() && url.authority[0] == '[')
    {
        const auto close = url.authority.find(']');
        if (close == std::string::npos || (close + 1 != url.authority.size() && colon != close + 1))
            return std::nullopt;
        url.host = url.authority.substr(1, close - 1);
        colon = close + 1 == url.authority.size() ? std::string::npos : colon;
    }
    else
        url.host = url.authority.substr(0, colon);
    if (colon != std::string::npos)
    {
        const auto digits = url.authority.substr(colon + 1);
        if (digits.empty() || digits.size() > 5 ||
            digits.find_first_not_of("0123456789") != std::string::npos ||
            std::stoul(digits) == 0 || std::stoul(digits) > 65535)
            return std::nullopt;
        url.port = static_cast<uint16_t>(std::stoul(digits));
    }
    if (url.host.empty() || url.host.find_first_of("@ ") != std::string::npos)
        return std::nullopt;
    return url;
}
} // namespace

bool detail::Endpoint::Connection::SendConnect()
{
    auto stream = std::make_shared<Stream>();
    stream->connection = this;
    stream->local = true;
    stream->kind = RequestStream;
    if (QUIC_FAILED(owner.api->StreamOpen(handle, QUIC_STREAM_OPEN_FLAG_NONE, StreamCallback,
                                          stream.get(), &stream->handle)))
        return false;
    Track(stream);
    if (QUIC_FAILED(owner.api->StreamStart(stream->handle, QUIC_STREAM_START_FLAG_IMMEDIATE)))
        return false;
    return Send(*stream, ConnectRequest(authority, path, origin,
                                        peer_settings.Has(ProtocolVersion::Draft02)));
}

void detail::Endpoint::Connection::OnResponse(Stream &stream)
{
    const auto status = stream.headers.status;
    if (status < 200)
    {
        stream.headers_seen = false; // Interim response; the final one follows.
        return;
    }
    if (status / 100 != 2)
    {
        stream.finished = true;
        ++owner.counters->sessions_rejected;
        return Fail("CONNECT rejected with HTTP status " + std::to_string(status));
    }
    auto opened = NewSession(request);
    if (Activate(stream, opened))
        Publish(opened);
}

QUIC_STATUS detail::Endpoint::Connection::OnCertificate(QUIC_CONNECTION_EVENT &event)
{
    // USE_PORTABLE_CERTIFICATES: the certificate is a QUIC_BUFFER holding DER.
    const auto *der =
        reinterpret_cast<const QUIC_BUFFER *>(event.PEER_CERTIFICATE_RECEIVED.Certificate);
    bool accepted = false;
    try
    {
        accepted = der && der->Length && owner.VerifyCertificate(der->Buffer, der->Length);
    }
    catch (...)
    {
        ++owner.counters->callback_errors;
        owner.Log(LogLevel::Error, "verify_certificate callback threw");
    }
    if (accepted)
        return QUIC_STATUS_SUCCESS;
    std::lock_guard<std::mutex> lock(send_mutex);
    failure = "server certificate rejected";
    return QUIC_STATUS_BAD_CERTIFICATE;
}

void detail::Endpoint::Connection::Fail(std::string reason)
{
    owner.Log(LogLevel::Warning, reason);
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        if (failure.empty())
            failure = std::move(reason);
    }
    Shutdown(H3NoError);
}

bool Client::Impl::Acquire(std::string &error)
{
    const Key key{config.idle_timeout_ms, config.handshake_timeout_ms,
                  config.max_incoming_bidirectional_streams,
                  config.max_incoming_unidirectional_streams, !!config.verify_certificate};
    std::lock_guard<std::mutex> lock(shared_mutex);
    shared = shared_cache[key].lock();
    if (!shared)
    {
        auto created = std::make_shared<Shared>();
        if (!Open(error)) // Opens api and registration into this endpoint.
            return false;
        created->api = api;
        created->registration = registration;
        auto settings = Settings();
        settings.PeerBidiStreamCount = config.max_incoming_bidirectional_streams;
        QUIC_BUFFER alpn{2, reinterpret_cast<uint8_t *>(const_cast<char *>("h3"))};
        QUIC_CREDENTIAL_CONFIG credentials{};
        credentials.Type = QUIC_CREDENTIAL_TYPE_NONE;
        credentials.Flags = QUIC_CREDENTIAL_FLAG_CLIENT;
        if (config.verify_certificate)
            credentials.Flags |= QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION |
                                 QUIC_CREDENTIAL_FLAG_INDICATE_CERTIFICATE_RECEIVED |
                                 QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES;
        auto status = api->ConfigurationOpen(registration, &alpn, 1, &settings, sizeof(settings),
                                             nullptr, &created->configuration);
        if (QUIC_SUCCEEDED(status))
            status = api->ConfigurationLoadCredential(created->configuration, &credentials);
        if (QUIC_FAILED(status))
        {
            error = "MsQuic TLS configuration failed: " + std::to_string(status);
            api = nullptr;
            registration = nullptr;
            return false; // ~Shared closes whatever was opened.
        }
        shared = created;
        shared_cache[key] = created;
    }
    api = shared->api;
    registration = shared->registration;
    configuration = shared->configuration;
    return true;
}

Client::Client(ClientConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Client::~Client() = default;
void Client::Close()
{
    impl_->Close();
}
EndpointStatistics Client::GetStatistics() const
{
    return impl_->counters->Snapshot();
}

bool Client::Connect(std::string &error)
{
    auto &c = *impl_;
    error.clear();
    {
        std::lock_guard<std::mutex> lock(c.connections_mutex);
        if (!c.connections.empty())
            error = "A connection is already in progress or open";
    }
    const auto url = ParseUrl(c.config.url);
    if (error.empty() && !url)
        error = "Invalid URL: expected https://host[:port]/path";
    if (error.empty() && !c.config.stream_send_queue_bytes)
        error = "A positive stream send queue is required";
    if (error.empty() && !c.configuration && !c.Acquire(error))
        error = error.empty() ? "MsQuic initialization failed" : error;
    if (!error.empty())
    {
        c.Log(LogLevel::Error, error);
        return false;
    }
    auto connection = std::make_shared<Impl::Connection>(c, nullptr, true);
    connection->authority = url->authority;
    connection->path = url->path;
    connection->origin = c.config.origin;
    connection->request = {url->authority, url->path, c.config.origin, url->host, url->port};
    auto status =
        c.api->ConnectionOpen(c.registration, Impl::Connection::Callback, connection.get(),
                              &connection->handle);
    if (QUIC_SUCCEEDED(status))
    {
        {
            std::lock_guard<std::mutex> lock(c.connections_mutex);
            c.connections.emplace(connection->handle, connection);
            ++c.counters->active_connections;
        }
        status = c.api->ConnectionStart(connection->handle, c.configuration,
                                        QUIC_ADDRESS_FAMILY_UNSPEC, url->host.c_str(), url->port);
        if (QUIC_FAILED(status))
        {
            c.api->ConnectionClose(connection->handle);
            std::lock_guard<std::mutex> lock(c.connections_mutex);
            c.connections.erase(connection->handle);
            --c.counters->active_connections;
        }
    }
    if (QUIC_FAILED(status))
    {
        error = "MsQuic connection start failed: " + std::to_string(status);
        c.Log(LogLevel::Error, error);
        return false;
    }
    return true;
}
} // namespace libwt
