#pragma once

#include <libwt/Session.hpp>

namespace libwt
{
struct ServerTestAccess;

struct ServerConfig : EndpointConfig
{
    std::string bind_address = "127.0.0.1";
    uint16_t port = 4433;
    std::string certificate_file;
    std::string private_key_file;
    size_t max_connections = 1024;
    // Return false to reject CONNECT with HTTP 403. No Session is exposed yet.
    std::function<bool(const Request &)> on_request;
};

class Server
{
  public:
    explicit Server(ServerConfig config);
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // Lifecycle calls must be serialized by the application. Stop waits for all
    // callbacks; application callback state must outlive Stop/the destructor.
    bool Start(std::string &error);
    void Stop();
    // Stops accepting connections, sends GOAWAY and DRAIN_WEBTRANSPORT_SESSION, waits up to
    // timeout_ms for the sessions to end, closes the rest with Session::Close(code, reason)
    // (their cause is EndpointStopped), waits up to close_timeout_ms for the peers' FINs,
    // then behaves like Stop. Blocks like Stop.
    void Shutdown(uint32_t timeout_ms, uint32_t code = 0, std::string_view reason = {});
    EndpointStatistics GetStatistics() const;
    // Transactional TLS rotation for new connections; live sessions stay open.
    bool ReloadCertificate(const std::string &certificate_file, const std::string &private_key_file,
                           std::string &error);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend struct ServerTestAccess;
    friend class Stream;
};
} // namespace libwt
