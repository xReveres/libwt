#include "Http3Utils.hpp"
#include <cstdlib>
#include <iostream>
#include <random>

using namespace libwt::detail;
#define REQUIRE(condition)                                                                         \
    do                                                                                             \
    {                                                                                              \
        if (!(condition))                                                                          \
        {                                                                                          \
            std::cerr << __LINE__ << ": " #condition "\n";                                         \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

static void Literal(Bytes &block, const std::string &name, const std::string &value)
{
    if (name.size() < 7)
        block.push_back(0x20 | static_cast<uint8_t>(name.size()));
    else
    {
        block.push_back(0x27);
        block.push_back(static_cast<uint8_t>(name.size() - 7));
    }
    block.insert(block.end(), name.begin(), name.end());
    block.push_back(static_cast<uint8_t>(value.size()));
    block.insert(block.end(), value.begin(), value.end());
}

int main()
{
    for (uint64_t value :
         {uint64_t(0), uint64_t(63), uint64_t(64), uint64_t(16383), uint64_t(16384),
          (uint64_t(1) << 30) - 1, uint64_t(1) << 30, (uint64_t(1) << 62) - 1})
    {
        Bytes encoded;
        WriteVarInt(encoded, value);
        for (size_t truncated = 0; truncated < encoded.size(); ++truncated)
        {
            size_t offset = 0;
            uint64_t decoded = 0;
            REQUIRE(!ReadVarInt(encoded.data(), truncated, offset, decoded));
            REQUIRE(offset == 0);
        }
        size_t offset = 0;
        uint64_t decoded = 0;
        REQUIRE(ReadVarInt(encoded.data(), encoded.size(), offset, decoded));
        REQUIRE(decoded == value && offset == encoded.size());
    }
    PeerSettings settings;
    Bytes valid{0x33, 1};
    WriteVarInt(valid, WebTransportMaxSessionsDraft07Setting);
    WriteVarInt(valid, 1);
    REQUIRE(ParseSettings(valid.data(), valid.size(), settings));
    REQUIRE(settings.datagrams && settings.versions);
    for (const Bytes &invalid :
         {Bytes{0x33, 1, 0x33, 1}, Bytes{2, 0}, Bytes{8, 2}, Bytes{0x33}, Bytes{0x33, 2}})
        REQUIRE(!ParseSettings(invalid.data(), invalid.size(), settings));

    for (uint64_t draft : {EnableWebTransportDraft02Setting, WebTransportMaxSessionsDraft07Setting,
                           WebTransportMaxSessionsDraft14Setting})
    {
        PeerSettings single;
        Bytes only{0x33, 1};
        WriteVarInt(only, draft);
        WriteVarInt(only, 1);
        REQUIRE(ParseSettings(only.data(), only.size(), single));
        REQUIRE(single.datagrams && single.versions);
    }
    for (uint64_t setting :
         {WebTransportMaxSessionsDraft07Setting, WebTransportMaxSessionsDraft14Setting})
    {
        PeerSettings many, zero;
        Bytes five{0x33, 1}, off{0x33, 1};
        WriteVarInt(five, setting);
        WriteVarInt(five, 5);
        WriteVarInt(off, setting);
        WriteVarInt(off, 0);
        REQUIRE(ParseSettings(five.data(), five.size(), many) && many.versions);
        REQUIRE(ParseSettings(off.data(), off.size(), zero) && !zero.versions);
    }
    {
        PeerSettings both;
        Bytes two{0x33, 1};
        WriteVarInt(two, EnableWebTransportDraft02Setting);
        WriteVarInt(two, 2);
        REQUIRE(!ParseSettings(two.data(), two.size(), both));
        Bytes all = Settings(false);
        all.erase(all.begin(), all.begin() + 3); // Control stream type, frame type and length.
        REQUIRE(ParseSettings(all.data(), all.size(), both));
        REQUIRE(both.Has(libwt::ProtocolVersion::Draft02) && both.Has(libwt::ProtocolVersion::Draft07) &&
                both.Has(libwt::ProtocolVersion::Draft14) && both.Newest() == libwt::ProtocolVersion::Draft14);
    }
    {
        PeerSettings none;
        const Bytes datagrams_only{0x33, 1};
        REQUIRE(ParseSettings(datagrams_only.data(), datagrams_only.size(), none));
        REQUIRE(none.datagrams && !none.versions);
    }

    // WebTransport stream preamble: 0x41 bidirectional, 0x54 unidirectional, then session id.
    for (bool bidirectional : {true, false})
        for (uint64_t session : {uint64_t(0), uint64_t(4), uint64_t(60), uint64_t(16380),
                                 uint64_t(1) << 20, (uint64_t(1) << 40) + 4})
        {
            const Bytes header = StreamHeader(bidirectional, session);
            const uint64_t expected = bidirectional ? 0x41 : 0x54;
            REQUIRE(header[0] == 0x40 && header[1] == expected);
            Bytes with_payload = header;
            with_payload.push_back(0xaa);
            size_t offset = 0;
            uint64_t type = 0, decoded = 0;
            REQUIRE(
                ParseStreamHeader(with_payload.data(), with_payload.size(), offset, type, decoded));
            REQUIRE(type == expected && decoded == session && offset == header.size());
            for (size_t truncated = 0; truncated < header.size(); ++truncated)
            {
                size_t cursor = 0;
                uint64_t t = 7, s = 9;
                REQUIRE(!ParseStreamHeader(header.data(), truncated, cursor, t, s));
                REQUIRE(cursor == 0);
            }
            // A non-zero starting offset is honored and preserved on failure.
            Bytes shifted{0xee, 0xee};
            shifted.insert(shifted.end(), header.begin(), header.end());
            offset = 2;
            REQUIRE(ParseStreamHeader(shifted.data(), shifted.size(), offset, type, decoded));
            REQUIRE(decoded == session && offset == shifted.size());
            offset = 2;
            REQUIRE(!ParseStreamHeader(shifted.data(), shifted.size() - 1, offset, type, decoded));
            REQUIRE(offset == 2);
        }

    // Error code mapping (draft-02 and draft-07 share it).
    REQUIRE(WebTransportErrorToHttp3(0) == 0x52e4a40fa8db);
    REQUIRE(WebTransportErrorToHttp3(0x1d) == 0x52e4a40fa8db + 0x1d);
    REQUIRE(WebTransportErrorToHttp3(0x1e) == 0x52e4a40fa8db + 0x1f);
    REQUIRE(WebTransportErrorToHttp3(0xffffffff) == 0x52e5ac983162);
    {
        uint32_t value = 99;
        REQUIRE(Http3ToWebTransportError(0x52e4a40fa8db, value) && value == 0);
        REQUIRE(Http3ToWebTransportError(0x52e4a40fa8db + 0x1d, value) && value == 0x1d);
        REQUIRE(Http3ToWebTransportError(0x52e4a40fa8db + 0x1f, value) && value == 0x1e);
        REQUIRE(Http3ToWebTransportError(0x52e5ac983162, value) && value == 0xffffffff);
    }
    auto sample = [](uint32_t code)
    {
        uint32_t decoded = ~code;
        const uint64_t http3 = WebTransportErrorToHttp3(code);
        REQUIRE(http3 >= WebTransportApplicationErrorFirst &&
                http3 <= WebTransportApplicationErrorLast);
        REQUIRE((http3 - 0x21) % 0x1f != 0); // Never a reserved GREASE codepoint.
        REQUIRE(Http3ToWebTransportError(http3, decoded) && decoded == code);
    };
    for (uint32_t code = 0; code < 5000; ++code)
        sample(code);
    for (uint32_t code = 0xffffffff - 5000; code != 0; ++code)
        sample(code);
    for (uint64_t code = 1; code < 0xffffffff; code = code * 3 + 7)
        sample(static_cast<uint32_t>(code));
    {
        // Mapping is strictly increasing, and no codepoint in range is skipped except reserved.
        uint64_t previous = WebTransportErrorToHttp3(0);
        for (uint32_t code = 1; code < 5000; ++code)
        {
            const uint64_t next = WebTransportErrorToHttp3(code);
            REQUIRE(next == previous + 1 || next == previous + 2);
            previous = next;
        }
        uint32_t value = 0;
        size_t reserved = 0;
        for (uint64_t code = WebTransportApplicationErrorFirst;
             code < WebTransportApplicationErrorFirst + 5000; ++code)
            if ((code - 0x21) % 0x1f == 0)
            {
                ++reserved;
                REQUIRE(!Http3ToWebTransportError(code, value));
            }
        REQUIRE(reserved > 100);
        for (uint64_t code :
             {uint64_t(0), uint64_t(0x100), uint64_t(0x10b), WebTransportApplicationErrorFirst - 1,
              WebTransportApplicationErrorLast + 1, UINT64_MAX})
            REQUIRE(!Http3ToWebTransportError(code, value));
    }

    {
        // Properties over a fixed-seed random sample: encodings are minimal and invertible,
        // and the error code mapping is a bijection between 32-bit codes and non-reserved ones.
        std::mt19937_64 random(1);
        for (int i = 0; i < 20000; ++i)
        {
            const uint64_t value = random() >> (random() % 62 + 2); // Up to 2^62-1.
            Bytes encoded;
            WriteVarInt(encoded, value);
            size_t offset = 0;
            uint64_t decoded = 0;
            REQUIRE(encoded.size() == VarIntSize(value));
            REQUIRE(ReadVarInt(encoded.data(), encoded.size(), offset, decoded));
            REQUIRE(decoded == value && offset == encoded.size());
            const auto code = static_cast<uint32_t>(random() >> (random() % 33 + 31));
            uint32_t back = ~code;
            REQUIRE(Http3ToWebTransportError(WebTransportErrorToHttp3(code), back) && back == code);
            const uint64_t http3 = WebTransportApplicationErrorFirst +
                                   random() % (WebTransportApplicationErrorLast -
                                               WebTransportApplicationErrorFirst + 1);
            if ((http3 - 0x21) % 0x1f == 0)
                REQUIRE(!Http3ToWebTransportError(http3, back));
            else
                REQUIRE(Http3ToWebTransportError(http3, back) &&
                        WebTransportErrorToHttp3(back) == http3);
        }
    }

    Bytes block{0, 0};
    Literal(block, ":method", "CONNECT");
    Literal(block, ":scheme", "https");
    Literal(block, ":authority", "localhost");
    Literal(block, ":path", "/echo");
    Literal(block, ":protocol", "webtransport");
    auto empty_origin = block;
    Literal(empty_origin, "origin", "");
    Literal(block, "origin", "https://localhost");
    ConnectHeaders headers;
    REQUIRE(!DecodeConnectHeaders(empty_origin.data(), empty_origin.size(), 0, headers));
    auto duplicate_origin = block;
    Literal(duplicate_origin, "origin", "https://localhost");
    REQUIRE(!DecodeConnectHeaders(duplicate_origin.data(), duplicate_origin.size(), 0, headers));
    REQUIRE(DecodeConnectHeaders(block.data(), block.size(), 0, headers));
    REQUIRE(headers.path == "/echo" && headers.authority == "localhost");
    for (size_t i = 0; i < block.size(); ++i)
    {
        // Truncations before all required pseudo-headers must not create a session.
        if (i < block.size() - 26)
            REQUIRE(!DecodeConnectHeaders(block.data(), i, 0, headers));
    }
    auto duplicate = block;
    Literal(duplicate, ":path", "/other");
    REQUIRE(!DecodeConnectHeaders(duplicate.data(), duplicate.size(), 0, headers));
    auto uppercase = block;
    Literal(uppercase, "Origin", "https://localhost");
    REQUIRE(!DecodeConnectHeaders(uppercase.data(), uppercase.size(), 0, headers));
    auto dynamic = block;
    dynamic[0] = 1;
    REQUIRE(!DecodeConnectHeaders(dynamic.data(), dynamic.size(), 0, headers));
    const Bytes large(MaxHeadersBytes + 1, 0);
    REQUIRE(!DecodeConnectHeaders(large.data(), large.size(), 0, headers));

    // Client request round trip.
    const auto strip = [](const Bytes &frame) {
        size_t offset = 0;
        uint64_t type = 0, length = 0;
        REQUIRE(ReadVarInt(frame.data(), frame.size(), offset, type) && type == HeadersFrame);
        REQUIRE(ReadVarInt(frame.data(), frame.size(), offset, length));
        REQUIRE(offset + length == frame.size());
        return Bytes(frame.begin() + static_cast<std::ptrdiff_t>(offset), frame.end());
    };
    const std::string long_path = "/" + std::string(299, 'p');
    for (const auto &[path, origin] : {std::pair<std::string, std::string>{"/echo", "https://x.test"},
                                       {long_path, "https://x.test"},
                                       {"/echo", ""}})
    {
        const auto request = strip(ConnectRequest("example.com:4433", path, origin, true));
        ConnectHeaders decoded;
        REQUIRE(DecodeConnectHeaders(request.data(), request.size(), 0, decoded));
        REQUIRE(decoded.method == "CONNECT" && decoded.scheme == "https" &&
                decoded.protocol == "webtransport" && decoded.authority == "example.com:4433");
        REQUIRE(decoded.path == path && decoded.origin == origin && decoded.status == 0);
        REQUIRE(!DecodeResponseHeaders(request.data(), request.size(), 0, decoded));
        REQUIRE(decoded.draft02);
        const auto plain = strip(ConnectRequest("example.com:4433", path, origin, false));
        REQUIRE(DecodeConnectHeaders(plain.data(), plain.size(), 0, decoded) && !decoded.draft02);
    }
    for (unsigned status : {200u, 403u})
    {
        const auto response = strip(Response(status));
        ConnectHeaders decoded;
        REQUIRE(DecodeResponseHeaders(response.data(), response.size(), 0, decoded));
        REQUIRE(decoded.status == status && decoded.method.empty() && decoded.path.empty());
        REQUIRE(!DecodeConnectHeaders(response.data(), response.size(), 0, decoded));
        REQUIRE(Response(status, true).size() > Response(status).size());
    }
    for (const char *bad : {"99", "600", "2000", "20a", ""})
    {
        Bytes block{0, 0};
        block.push_back(0x5f);
        block.push_back(9);
        block.push_back(static_cast<uint8_t>(std::string(bad).size()));
        block.insert(block.end(), bad, bad + std::string(bad).size());
        ConnectHeaders decoded;
        REQUIRE(!DecodeResponseHeaders(block.data(), block.size(), 0, decoded));
    }
    const auto has_setting = [](const Bytes &stream, uint64_t wanted) {
        size_t offset = 1; // Skip the control stream type.
        uint64_t type = 0, length = 0;
        REQUIRE(ReadVarInt(stream.data(), stream.size(), offset, type) && type == SettingsFrame);
        REQUIRE(ReadVarInt(stream.data(), stream.size(), offset, length));
        const size_t end = offset + length;
        REQUIRE(end == stream.size());
        bool found = false;
        while (offset < end)
        {
            uint64_t id = 0, value = 0;
            REQUIRE(ReadVarInt(stream.data(), end, offset, id) &&
                    ReadVarInt(stream.data(), end, offset, value));
            found |= id == wanted;
        }
        return found;
    };
    REQUIRE(has_setting(Settings(), EnableConnectProtocolSetting));
    REQUIRE(has_setting(Settings(true), EnableConnectProtocolSetting));
    REQUIRE(!has_setting(Settings(false), EnableConnectProtocolSetting));
    REQUIRE(has_setting(Settings(false), DatagramSetting));
    for (uint64_t setting : {EnableWebTransportDraft02Setting, WebTransportMaxSessionsDraft07Setting,
                             WebTransportMaxSessionsDraft14Setting})
        REQUIRE(has_setting(Settings(true), setting) && has_setting(Settings(false), setting));
    // CLOSE_WEBTRANSPORT_SESSION: DATA frame, capsule type, length, 4-byte code, reason.
    auto round_trip = [](uint32_t code, const std::string &reason)
    {
        const auto frame = CloseCapsule(code, reason);
        size_t offset = 0;
        uint64_t type, length;
        REQUIRE(ReadVarInt(frame.data(), frame.size(), offset, type) && type == DataFrame);
        REQUIRE(ReadVarInt(frame.data(), frame.size(), offset, length) &&
                length == frame.size() - offset);
        REQUIRE(ReadVarInt(frame.data(), frame.size(), offset, type) &&
                type == CloseWebTransportSessionCapsule);
        REQUIRE(ReadVarInt(frame.data(), frame.size(), offset, length) &&
                length == frame.size() - offset && length >= MinCloseCapsuleBytes &&
                length <= MaxCloseCapsuleBytes);
        return ParseCloseCapsule(frame.data() + offset, length);
    };
    for (uint32_t code : {0u, 7u, 0xffffffffu})
    {
        const auto info = round_trip(code, "");
        REQUIRE(info.cause == libwt::SessionCloseCause::PeerClose && info.code == code &&
                info.reason.empty());
    }
    REQUIRE(CloseCapsule(0x01020304, "ab") ==
            (Bytes{0, 9, 0x68, 0x43, 6, 1, 2, 3, 4, 'a', 'b'}));
    REQUIRE(Goaway(4) == (Bytes{7, 1, 4}));
    REQUIRE(Goaway(0x1234) == (Bytes{7, 2, 0x52, 0x34}));
    REQUIRE(DrainCapsule() == (Bytes{0, 5, 0x80, 0, 0x78, 0xae, 0}));
    REQUIRE(round_trip(1, "bye").reason == "bye");
    REQUIRE(round_trip(1, std::string(1024, 'x')).reason.size() == 1024);
    REQUIRE(round_trip(1, std::string(1025, 'x')).reason == std::string(1024, 'x'));
    // 511 two-byte characters fill 1022 bytes; the next one would cross byte 1024.
    std::string wide;
    for (int i = 0; i < 513; ++i)
        wide += "\xc3\xa9";
    REQUIRE(round_trip(1, wide).reason == wide.substr(0, 1024));
    // A 4-byte character straddling the limit is dropped whole.
    const std::string straddle = std::string(1022, 'x') + "\xf0\x9f\x98\x80";
    REQUIRE(round_trip(1, straddle).reason == std::string(1022, 'x'));
    REQUIRE(round_trip(1, std::string(1020, 'x') + "\xf0\x9f\x98\x80").reason.size() == 1024);
    // Invalid UTF-8 (stray continuation, overlong, surrogate, truncated) is cut off.
    for (const char *bad : {"\x80", "\xc0\x80", "\xed\xa0\x80", "\xe2\x82", "\xf5\x80\x80\x80"})
        REQUIRE(round_trip(1, std::string("ok") + bad + "tail").reason == "ok");
    REQUIRE(Utf8Prefix("\xe2\x82\xac") == 3 && Utf8Prefix("\xe2\x82\xac", 2) == 0);
    std::cout << "libwt protocol tests passed\n";
}
