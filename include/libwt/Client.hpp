#pragma once

#include <libwt/Session.hpp>

namespace libwt
{
struct ClientConfig : EndpointConfig
{
    // https://host[:port]/path; the port defaults to 443.
    std::string url;
    // Sent as the origin header when nonempty.
    std::string origin;
    // Receives the server's leaf certificate (DER) during the handshake; return false to
    // reject it. Replaces system trust-store validation, e.g. to pin a SHA-256 hash like
    // the browser's serverCertificateHashes. Empty: the system trust store validates.
    std::function<bool(const uint8_t *der, size_t size)> verify_certificate;
    // The connection ended without a session: handshake, certificate, SETTINGS or a
    // non-200 CONNECT response, or Close() before a session. Neither on_session nor
    // on_close is called then.
    std::function<void(const std::string &reason)> on_failure;
};

// One WebTransport session over one QUIC connection. Sessions and streams behave as on
// the server; Session::GetRequest returns what was sent, with the server's host and port.
class Client
{
  public:
    explicit Client(ClientConfig config);
    ~Client();
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Starts connecting and returns at once; the result arrives as on_session or
    // on_failure. False with an error for invalid configuration, a failure to start, or
    // a connection still in progress or open. Lifecycle calls must be serialized by the
    // application; Close waits for all callbacks (do not call it from one).
    bool Connect(std::string &error);
    void Close();
    EndpointStatistics GetStatistics() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace libwt
