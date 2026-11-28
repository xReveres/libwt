#include "Http3Utils.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size)
        return 0;
    libwt::detail::ConnectHeaders headers;
    libwt::detail::DecodeResponseHeaders(data + 1, size - 1, uint64_t(data[0]) * 4, headers);
    return 0;
}
