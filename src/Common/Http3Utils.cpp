#include "Http3Utils.hpp"

#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace libwt::detail
{
bool ReadVarInt(const uint8_t *data, size_t size, size_t &offset, uint64_t &value)
{
    if (offset >= size)
        return false;
    const size_t length = size_t(1) << (data[offset] >> 6);
    if (length > size - offset)
        return false;
    value = data[offset] & 0x3f;
    for (size_t i = 1; i < length; ++i)
        value = (value << 8) | data[offset + i];
    offset += length;
    return true;
}

size_t VarIntSize(uint64_t value)
{
    return value < 64 ? 1 : value < 16384 ? 2 : value < (uint64_t(1) << 30) ? 4 : 8;
}

void WriteVarInt(Bytes &out, uint64_t value)
{
    if (value >= (uint64_t(1) << 62))
        throw std::invalid_argument("QUIC variable integer exceeds 62 bits");
    const size_t length = VarIntSize(value);
    const size_t begin = out.size();
    out.resize(begin + length);
    for (size_t i = length; i > 0; --i)
    {
        out[begin + i - 1] = static_cast<uint8_t>(value);
        value >>= 8;
    }
    out[begin] |= length == 1 ? 0 : length == 2 ? 0x40 : length == 4 ? 0x80 : 0xc0;
}

Bytes Frame(uint64_t type, const Bytes &payload)
{
    Bytes out;
    WriteVarInt(out, type);
    WriteVarInt(out, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

Bytes Settings(bool server)
{
    Bytes payload;
    for (auto setting : {std::pair<uint64_t, uint64_t>{QpackMaxTableCapacitySetting, 0},
                         {QpackBlockedStreamsSetting, 0},
                         {MaxFieldSectionSizeSetting, MaxHeadersBytes},
                         {EnableConnectProtocolSetting, 1},
                         {DatagramSetting, 1},
                         {EnableWebTransportDraft02Setting, 1},
                         {WebTransportMaxSessionsDraft07Setting, 1},
                         {WebTransportMaxSessionsDraft14Setting, 1}})
    {
        if (!server && setting.first == EnableConnectProtocolSetting)
            continue;
        WriteVarInt(payload, setting.first);
        WriteVarInt(payload, setting.second);
    }
    Bytes out{ControlStream};
    const auto frame = Frame(SettingsFrame, payload);
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}

namespace
{
// RFC 7541 section 5.1 prefix integer; `first` holds the pattern bits above the prefix.
void WritePrefixInt(Bytes &out, uint8_t first, unsigned prefix_bits, uint64_t value)
{
    const uint64_t max = (uint64_t(1) << prefix_bits) - 1;
    if (value < max)
    {
        out.push_back(first | static_cast<uint8_t>(value));
        return;
    }
    out.push_back(first | static_cast<uint8_t>(max));
    value -= max;
    while (value >= 128)
    {
        out.push_back(static_cast<uint8_t>(value % 128 + 128));
        value /= 128;
    }
    out.push_back(static_cast<uint8_t>(value));
}

// Non-Huffman string value: H=0, 7-bit length prefix.
void WriteValue(Bytes &out, const std::string &value)
{
    WritePrefixInt(out, 0, 7, value.size());
    out.insert(out.end(), value.begin(), value.end());
}

// Literal with static name reference (01NT xxxx, N=0, T=1).
void WriteNameRef(Bytes &out, unsigned index, const std::string &value)
{
    WritePrefixInt(out, 0x50, 4, index);
    WriteValue(out, value);
}

// Literal with literal name (001N Hxxx, N=0, H=0).
void WriteLiteral(Bytes &out, const std::string &name, const std::string &value)
{
    WritePrefixInt(out, 0x20, 3, name.size());
    out.insert(out.end(), name.begin(), name.end());
    WriteValue(out, value);
}
} // namespace

Bytes Response(unsigned status, bool draft02)
{
    // QPACK without dynamic entries: Required Insert Count=0, Delta Base=0.
    Bytes block{0, 0};
    if (status == 200)
        block.push_back(0xd9); // Static table index 25: :status=200.
    else
        WriteNameRef(block, 24, std::to_string(status)); // Static index 24 (:status).
    if (draft02)
        WriteLiteral(block, "sec-webtransport-http3-draft", "draft02");
    return Frame(HeadersFrame, block);
}

Bytes ConnectRequest(const std::string &authority, const std::string &path,
                     const std::string &origin, bool draft02)
{
    Bytes block{0, 0};
    block.push_back(0xc0 | 15); // Static index 15: :method=CONNECT.
    block.push_back(0xc0 | 23); // Static index 23: :scheme=https.
    WriteNameRef(block, 0, authority);
    WriteNameRef(block, 1, path);
    WriteLiteral(block, ":protocol", "webtransport");
    if (!origin.empty())
        WriteNameRef(block, 90, origin); // Static index 90: origin.
    if (draft02)
        WriteLiteral(block, "sec-webtransport-http3-draft02", "1");
    return Frame(HeadersFrame, block);
}

Bytes StreamHeader(bool bidirectional, uint64_t session_id)
{
    Bytes out;
    WriteVarInt(out, bidirectional ? WebTransportStreamFrame : WebTransportUnidirectionalStream);
    WriteVarInt(out, session_id);
    return out;
}

bool ParseStreamHeader(const uint8_t *data, size_t size, size_t &offset, uint64_t &type,
                       uint64_t &session_id)
{
    size_t cursor = offset;
    if (!ReadVarInt(data, size, cursor, type) || !ReadVarInt(data, size, cursor, session_id))
        return false;
    offset = cursor;
    return true;
}

uint64_t WebTransportErrorToHttp3(uint32_t code)
{
    return WebTransportApplicationErrorFirst + code + code / 0x1e;
}

bool Http3ToWebTransportError(uint64_t code, uint32_t &result)
{
    if (code < WebTransportApplicationErrorFirst || code > WebTransportApplicationErrorLast ||
        (code - 0x21) % 0x1f == 0)
        return false;
    const uint64_t shifted = code - WebTransportApplicationErrorFirst;
    result = static_cast<uint32_t>(shifted - shifted / 0x1f);
    return true;
}

size_t Utf8Prefix(std::string_view text, size_t limit)
{
    size_t offset = 0;
    while (offset < text.size())
    {
        const auto lead = static_cast<uint8_t>(text[offset]);
        const size_t length = lead < 0x80 ? 1 : lead >= 0xc2 && lead < 0xe0 ? 2
                              : lead >= 0xe0 && lead < 0xf0                 ? 3
                              : lead >= 0xf0 && lead < 0xf5                 ? 4
                                                                            : 0;
        if (!length || length > text.size() - offset || length > limit - offset)
            break;
        uint32_t point = length == 1 ? lead : lead & (0x7f >> length);
        for (size_t i = 1; i < length; ++i)
        {
            const auto next = static_cast<uint8_t>(text[offset + i]);
            if ((next & 0xc0) != 0x80)
                return offset;
            point = point << 6 | (next & 0x3f);
        }
        if ((length == 3 && point < 0x800) || (length == 4 && point < 0x10000) ||
            point > 0x10ffff || (point >= 0xd800 && point < 0xe000))
            break;
        offset += length;
    }
    return offset;
}

Bytes CloseCapsule(uint32_t code, std::string_view reason)
{
    reason = reason.substr(0, Utf8Prefix(reason, MaxCloseReasonBytes));
    Bytes capsule;
    WriteVarInt(capsule, CloseWebTransportSessionCapsule);
    WriteVarInt(capsule, MinCloseCapsuleBytes + reason.size());
    for (int shift = 24; shift >= 0; shift -= 8)
        capsule.push_back(static_cast<uint8_t>(code >> shift));
    capsule.insert(capsule.end(), reason.begin(), reason.end());
    return Frame(DataFrame, capsule);
}

Bytes Goaway(uint64_t id)
{
    Bytes payload;
    WriteVarInt(payload, id);
    return Frame(GoawayFrame, payload);
}

Bytes DrainCapsule()
{
    Bytes capsule;
    WriteVarInt(capsule, DrainWebTransportSessionCapsule);
    WriteVarInt(capsule, 0);
    return Frame(DataFrame, capsule);
}

SessionCloseInfo ParseCloseCapsule(const uint8_t *data, size_t size)
{
    SessionCloseInfo info;
    info.cause = SessionCloseCause::PeerClose;
    for (size_t i = 0; i < MinCloseCapsuleBytes; ++i)
        info.code = info.code << 8 | data[i];
    const std::string_view reason(reinterpret_cast<const char *>(data) + MinCloseCapsuleBytes,
                                  size - MinCloseCapsuleBytes);
    info.reason = reason.substr(0, Utf8Prefix(reason));
    return info;
}

bool ParseSettings(const uint8_t *data, size_t size, PeerSettings &settings)
{
    std::unordered_set<uint64_t> seen;
    size_t offset = 0;
    while (offset < size)
    {
        uint64_t id, value;
        if (!ReadVarInt(data, size, offset, id) || !ReadVarInt(data, size, offset, value) ||
            !seen.insert(id).second)
            return false;
        if (id >= ReservedHttp2SettingFirst && id <= ReservedHttp2SettingLast)
            return false;
        if ((id == EnableConnectProtocolSetting || id == DatagramSetting ||
             id == EnableWebTransportDraft02Setting) &&
            value > 1)
            return false;
        if (id == DatagramSetting)
            settings.datagrams = value == 1;
        if (value > 0)
            for (const auto &[setting, version] :
                 {std::pair{EnableWebTransportDraft02Setting, ProtocolVersion::Draft02},
                  {WebTransportMaxSessionsDraft07Setting, ProtocolVersion::Draft07},
                  {WebTransportMaxSessionsDraft14Setting, ProtocolVersion::Draft14}})
                if (id == setting)
                    settings.versions |= 1u << unsigned(version);
    }
    return true;
}
} // namespace libwt::detail
