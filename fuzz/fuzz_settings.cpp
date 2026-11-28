#include "Http3Utils.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    libwt::detail::PeerSettings settings;
    libwt::detail::ParseSettings(data, size, settings);
    return 0;
}
