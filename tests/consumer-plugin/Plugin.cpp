#include <libwt/Server.hpp>

extern "C" __attribute__((visibility("default"))) int libwt_plugin_probe()
{
    libwt::ServerConfig config;
    config.on_request = [](const libwt::Request &request) { return request.path == "/echo"; };
    libwt::Server server(config);
    return server.GetStatistics().connections_accepted == 0 ? 0 : 1;
}
