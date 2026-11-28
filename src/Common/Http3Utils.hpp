#pragma once

#include <libwt/Session.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace libwt::detail
{
using Bytes = std::vector<uint8_t>;
constexpr size_t MaxBufferedBytes = 32768;
constexpr size_t MaxHeadersBytes = 16384;
constexpr size_t MaxStreamsPerConnection = 32; // Slack beyond the configured stream limits.
constexpr unsigned MaxPendingSends = 64;
constexpr size_t MaxDatagramPayloadBytes = 65535;
constexpr uint64_t ConnectionFlowControlWindowBytes = 256 * 1024;
constexpr uint32_t StreamReceiveWindowBytes = 32768;
constexpr uint64_t ControlStream = 0;
constexpr uint64_t QpackEncoderStream = 2;
constexpr uint64_t QpackDecoderStream = 3;
constexpr uint64_t RequestStream = 4; // Internal marker for bidirectional streams.
constexpr uint64_t WebTransportUnidirectionalStream = 0x54;
constexpr uint64_t DataFrame = 0;
constexpr uint64_t HeadersFrame = 1;
constexpr uint64_t ReservedFrame2 = 2;
constexpr uint64_t CancelPushFrame = 3;
constexpr uint64_t SettingsFrame = 4;
constexpr uint64_t PushPromiseFrame = 5;
constexpr uint64_t ReservedFrame6 = 6;
constexpr uint64_t GoawayFrame = 7;
constexpr uint64_t ReservedFrame8 = 8;
constexpr uint64_t ReservedFrame9 = 9;
constexpr uint64_t MaxPushIdFrame = 0xd;
constexpr uint64_t WebTransportStreamFrame = 0x41;
constexpr uint64_t CloseWebTransportSessionCapsule = 0x2843;
constexpr uint64_t DrainWebTransportSessionCapsule = 0x78ae;
constexpr uint64_t MinCloseCapsuleBytes = 4;
constexpr size_t MaxCloseReasonBytes = 1024;
constexpr uint64_t MaxCloseCapsuleBytes = MinCloseCapsuleBytes + MaxCloseReasonBytes;
constexpr uint64_t QpackMaxTableCapacitySetting = 1;
constexpr uint64_t ReservedHttp2SettingFirst = 2;
constexpr uint64_t ReservedHttp2SettingLast = 5;
constexpr uint64_t MaxFieldSectionSizeSetting = 6;
constexpr uint64_t QpackBlockedStreamsSetting = 7;
constexpr uint64_t EnableConnectProtocolSetting = 8;
constexpr uint64_t DatagramSetting = 0x33;
constexpr uint64_t EnableWebTransportDraft02Setting = 0x2b603742;
constexpr uint64_t WebTransportMaxSessionsDraft07Setting = 0xc671706a;
constexpr uint64_t WebTransportMaxSessionsDraft14Setting = 0x14e9cd29;
constexpr uint8_t QpackSetCapacityZero = 0x20;
constexpr uint64_t H3NoError = 0x100;
constexpr uint64_t H3GeneralError = 0x101;
constexpr uint64_t H3StreamCreationError = 0x103;
constexpr uint64_t H3ClosedCriticalStream = 0x104;
constexpr uint64_t H3FrameUnexpected = 0x105;
constexpr uint64_t H3FrameError = 0x106;
constexpr uint64_t H3ExcessiveLoad = 0x107;
constexpr uint64_t H3SettingsError = 0x109;
constexpr uint64_t H3MissingSettings = 0x10a;
constexpr uint64_t H3RequestRejected = 0x10b;
constexpr uint64_t H3MessageError = 0x10e;
constexpr uint64_t QpackDecompressionFailed = 0x200;
constexpr uint64_t QpackEncoderStreamError = 0x201;
constexpr uint64_t QpackDecoderStreamError = 0x202;
constexpr uint64_t WebTransportStreamError = 0x170d7b68;
constexpr uint64_t WebTransportSessionGone = WebTransportStreamError;
constexpr uint64_t WebTransportApplicationErrorFirst = 0x52e4a40fa8db;
constexpr uint64_t WebTransportApplicationErrorLast = 0x52e5ac983162;

bool ReadVarInt(const uint8_t *data, size_t size, size_t &offset, uint64_t &value);
size_t VarIntSize(uint64_t value);
void WriteVarInt(Bytes &out, uint64_t value);
Bytes Frame(uint64_t type, const Bytes &payload);
// Clients omit SETTINGS_ENABLE_CONNECT_PROTOCOL.
Bytes Settings(bool server = true);
// draft02 echoes sec-webtransport-http3-draft: draft02 to a draft-02 client.
Bytes Response(unsigned status, bool draft02 = false);
// Complete HEADERS frame for an extended CONNECT (:protocol=webtransport); empty origin is omitted.
// draft02 adds sec-webtransport-http3-draft02: 1 for servers that advertised draft-02.
Bytes ConnectRequest(const std::string &authority, const std::string &path,
                     const std::string &origin, bool draft02);
// WebTransport stream preamble: signal 0x41 (bidirectional) or stream type 0x54
// (unidirectional) followed by the session ID; identical in drafts 02, 07 and 14.
Bytes StreamHeader(bool bidirectional, uint64_t session_id);
// False while incomplete; on success offset is past the header.
bool ParseStreamHeader(const uint8_t *data, size_t size, size_t &offset, uint64_t &type,
                       uint64_t &session_id);
uint64_t WebTransportErrorToHttp3(uint32_t code);
bool Http3ToWebTransportError(uint64_t code, uint32_t &result);

struct PeerSettings
{
    bool datagrams = false;
    unsigned versions = 0; // Bit (1 << ProtocolVersion) per advertised WebTransport draft.
    bool Has(ProtocolVersion version) const { return versions >> unsigned(version) & 1; }
    ProtocolVersion Newest() const
    {
        return Has(ProtocolVersion::Draft14)   ? ProtocolVersion::Draft14
               : Has(ProtocolVersion::Draft07) ? ProtocolVersion::Draft07
                                               : ProtocolVersion::Draft02;
    }
};
// Length of the longest valid UTF-8 prefix of text that is at most limit bytes.
size_t Utf8Prefix(std::string_view text, size_t limit = SIZE_MAX);
// DATA frame holding a CLOSE_WEBTRANSPORT_SESSION capsule; reason is cut like Utf8Prefix.
Bytes CloseCapsule(uint32_t code, std::string_view reason);
// GOAWAY frame carrying id.
Bytes Goaway(uint64_t id);
// DATA frame holding an empty DRAIN_WEBTRANSPORT_SESSION capsule.
Bytes DrainCapsule();
// Capsule value (code, reason) from a peer; a reason that is not valid UTF-8 is cut.
SessionCloseInfo ParseCloseCapsule(const uint8_t *data, size_t size);
bool ParseSettings(const uint8_t *data, size_t size, PeerSettings &settings);

struct ConnectHeaders
{
    std::string method, scheme, protocol, authority, path, origin;
    unsigned status = 0;
    bool draft02 = false; // sec-webtransport-http3-draft02: 1
};
bool DecodeConnectHeaders(const uint8_t *data, size_t size, uint64_t stream_id,
                          ConnectHeaders &headers);
// Decodes a response field section; requires :status and rejects request pseudo-headers.
bool DecodeResponseHeaders(const uint8_t *data, size_t size, uint64_t stream_id,
                           ConnectHeaders &headers);
} // namespace libwt::detail
