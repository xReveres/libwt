#include "Http3Utils.hpp"
#include <cstdlib>

using namespace libwt::detail;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    // The caller (Capsules) only passes values of this size.
    if (size < MinCloseCapsuleBytes || size > MaxCloseCapsuleBytes)
        return 0;
    const auto info = ParseCloseCapsule(data, size);
    if (info.reason.size() > MaxCloseReasonBytes || Utf8Prefix(info.reason) != info.reason.size())
        std::abort();
    return 0;
}
