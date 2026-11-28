#include "Http3Utils.hpp"
#include <cstdlib>

using namespace libwt::detail;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    size_t offset = 0;
    uint64_t type, session_id;
    if (ParseStreamHeader(data, size, offset, type, session_id) && offset > size)
        std::abort();
    for (offset = 0; ReadVarInt(data, size, offset, type);)
        if (offset > size || type >> 62)
            std::abort();
    return 0;
}
