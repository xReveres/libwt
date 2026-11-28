#pragma once
#include "Endpoint.hpp"
#include <libwt/Server.hpp>

namespace libwt
{
struct Server::Impl : detail::Endpoint
{
    ServerConfig config;
    HQUIC listener = nullptr;
    bool accepting = false;

    explicit Impl(ServerConfig value) : config(std::move(value)) {}
    const EndpointConfig &Config() const override { return config; }
    bool Admit(const Request &request) override
    {
        return config.on_request && config.on_request(request);
    }

    HQUIC CreateConfiguration(const std::string &cert, const std::string &key, std::string &error);
    static QUIC_STATUS QUIC_API ListenerCallback(HQUIC, void *context, QUIC_LISTENER_EVENT *event);
    void Stop();
    void Shutdown(uint32_t timeout_ms, uint32_t code, std::string reason);
};
} // namespace libwt
