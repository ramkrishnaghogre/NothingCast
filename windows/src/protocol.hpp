#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace nc {

constexpr uint8_t  PROTO_VERSION      = 0x01;
constexpr uint16_t DISCOVERY_PORT     = 47819;
constexpr uint16_t DEFAULT_TCP_PORT   = 47820;
constexpr uint16_t DEFAULT_UDP_PORT   = 47821;

// Handshake frame types
constexpr uint8_t HS_CLIENT_HELLO = 0x01;
constexpr uint8_t HS_SERVER_HELLO = 0x02;
constexpr uint8_t HS_SERVER_AUTH  = 0x03;
constexpr uint8_t HS_CLIENT_AUTH  = 0x04;
constexpr uint8_t HS_AUTH_OK      = 0x05;
constexpr uint8_t HS_AUTH_FAIL    = 0x06;

constexpr uint8_t MODE_PAIR   = 0x01;
constexpr uint8_t MODE_RESUME = 0x02;

constexpr uint8_t STATUS_OK           = 0x00;
constexpr uint8_t STATUS_ERR_UNPAIRED = 0x01;
constexpr uint8_t STATUS_ERR_BUSY     = 0x02;
constexpr uint8_t STATUS_ERR_VERSION  = 0x03;

// Encrypted control message types
constexpr uint8_t MSG_START_STREAM = 0x10;
constexpr uint8_t MSG_STREAM_READY = 0x11;
constexpr uint8_t MSG_REQ_KEYFRAME = 0x12;
constexpr uint8_t MSG_STOP_STREAM  = 0x13;
constexpr uint8_t MSG_PING         = 0x14;
constexpr uint8_t MSG_PONG         = 0x15;
constexpr uint8_t MSG_UNPAIR       = 0x16;

// UDP media constants
constexpr uint8_t STREAM_VIDEO_H264  = 0x01;
constexpr uint8_t STREAM_AUDIO_OPUS  = 0x02;
constexpr uint8_t STREAM_AUDIO_AAC   = 0x03;
constexpr uint8_t STREAM_AUDIO_PCM16 = 0x04;

constexpr uint8_t FLAG_KEYFRAME     = 0x01;
constexpr uint8_t FLAG_CONFIG       = 0x02;
constexpr uint8_t FLAG_END_OF_FRAME = 0x04;

constexpr size_t   MEDIA_HEADER_SIZE  = 22;
constexpr size_t   TAG_SIZE           = 16;
constexpr uint64_t MEDIA_SEQ_HIGH_BIT = 0x4000000000000000ULL;

constexpr size_t   UDP_HEADER_SIZE    = 20;
constexpr size_t   UDP_TAG_SIZE       = 16;
constexpr uint64_t UDP_SEQ_HIGH_BIT   = 0x8000000000000000ULL;

inline uint16_t readBE16(const uint8_t* p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}
inline uint32_t readBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8)  |  uint32_t(p[3]);
}
inline uint64_t readBE64(const uint8_t* p) {
    return (uint64_t(readBE32(p)) << 32) | uint64_t(readBE32(p + 4));
}
inline void writeBE16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}
inline void writeBE32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}
inline void writeBE64(uint8_t* p, uint64_t v) {
    writeBE32(p, static_cast<uint32_t>(v >> 32));
    writeBE32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

// Tiny helper to pull string / int values from flat JSON objects emitted by our Android app
inline std::string jsonGetString(const std::string& json, const std::string& key, const std::string& fallback = "") {
    std::string needle = "\"" + key + "\"";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return fallback;
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos || json[pos] != '"') return fallback;
    ++pos;
    std::string out;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) { ++pos; }
        out.push_back(json[pos++]);
    }
    return out;
}

inline int64_t jsonGetInt(const std::string& json, const std::string& key, int64_t fallback = 0) {
    std::string needle = "\"" + key + "\"";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return fallback;
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos) return fallback;
    bool neg = false;
    if (json[pos] == '-') { neg = true; ++pos; }
    int64_t val = 0;
    bool any = false;
    while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
        val = val * 10 + (json[pos++] - '0');
        any = true;
    }
    return any ? (neg ? -val : val) : fallback;
}

} // namespace nc
