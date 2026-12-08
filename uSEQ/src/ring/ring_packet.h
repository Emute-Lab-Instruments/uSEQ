#ifndef RING_PACKET_H
#define RING_PACKET_H

// Packets for the expander ring (vcv/docs/mini8o-expander-plan.md).
//
// On the wire each packet is COBS-encoded and ends with a 0x00 byte, so a
// receiver that starts mid-packet (hot-plug, a module moved in VCV Rack)
// recovers at the next 0x00. Before encoding:
//
//   type:u8  src:u8  dst:u8  seq:u8  len:u8  payload[len]  crc16:u16 (LE)
//
// The CRC (CRC-16/CCITT-FALSE) covers header and payload. Multi-byte payload
// fields are little-endian. No heap, no Arduino headers: shared by the
// firmware, the VCV plugin and native tests.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ring
{

constexpr size_t kHeaderSize  = 5;
constexpr size_t kCrcSize     = 2;
constexpr size_t kMaxPayload  = 240;
constexpr size_t kMaxRaw      = kHeaderSize + kMaxPayload + kCrcSize;
// COBS adds one byte per 254 plus one, and the 0x00 delimiter.
constexpr size_t kMaxEncoded  = kMaxRaw + kMaxRaw / 254 + 2;

constexpr uint8_t kMain       = 0;    // ring position of the main module
constexpr uint8_t kBroadcast  = 0xFF; // dst: every module
constexpr uint8_t kUnknownPos = 0xFE; // src of an expander not yet numbered

enum class PacketType : uint8_t
{
    EnumRequest = 1, // main -> all:   round:u8
    EnumReply   = 2, // node -> main:  round, position, uid:u32, product, first, count, flags
    Assign      = 3, // main -> all:   uid:u32, first:u8, flags:u8 (bit0 = clash)
    Code        = 4, // main -> node/all: request:u16, chunk:u8, last:u8, apply_at:u32, text
    Result      = 5, // node -> main:  request:u16, ok:u8, text (sent after its Diags)
    Diag        = 6, // node -> main:  request:u16, severity, category, start:u16, len:u16,
                     //                message \0 suggestion \0
    Time        = 7, // main -> all:   ring_us:u32, logical:f64, playing:u8
    Inputs      = 8, // main -> all:   ring_us:u32, cv[8]:f32
    Edge        = 9, // main -> all:   ring_us:u32, gate:u8, level:u8
};

struct Packet
{
    PacketType type = PacketType::EnumRequest;
    uint8_t src     = 0;
    uint8_t dst     = 0;
    uint8_t seq     = 0;
    uint8_t len     = 0;
    uint8_t payload[kMaxPayload] = {};
};

uint16_t crc16(const uint8_t* data, size_t length);

// Encode `p` into `out` (at least kMaxEncoded bytes), delimiter included.
// Returns the number of bytes written.
size_t encode(const Packet& p, uint8_t* out);

// Streaming decoder: feed bytes as they arrive; returns true when a whole,
// valid packet is ready in packet().
class Decoder
{
public:
    struct Stats
    {
        uint32_t packets      = 0;
        uint32_t crc_errors   = 0;
        uint32_t frame_errors = 0; // too long, too short, bad COBS
    };

    bool feed(uint8_t byte);
    const Packet& packet() const { return m_packet; }
    const Stats& stats() const { return m_stats; }
    void reset();

private:
    bool finish();

    uint8_t m_raw[kMaxRaw + 1] = {};
    size_t m_len               = 0;
    uint8_t m_code             = 0; // bytes left in the current COBS block
    bool m_block_has_zero      = false;
    bool m_overflow            = false;
    Packet m_packet;
    Stats m_stats;
};

// Little-endian payload writer / reader with bounds checks.
class Writer
{
public:
    explicit Writer(Packet& p) : m_p(p) { m_p.len = 0; }
    Writer& u8(uint8_t v) { return bytes(&v, 1); }
    Writer& u16(uint16_t v)
    {
        uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)};
        return bytes(b, 2);
    }
    Writer& u32(uint32_t v)
    {
        uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
        return bytes(b, 4);
    }
    Writer& f32(float v)
    {
        uint32_t u;
        std::memcpy(&u, &v, 4);
        return u32(u);
    }
    Writer& f64(double v)
    {
        uint64_t u;
        std::memcpy(&u, &v, 8);
        u32(uint32_t(u));
        return u32(uint32_t(u >> 32));
    }
    Writer& bytes(const void* data, size_t n)
    {
        if (m_p.len + n > kMaxPayload)
        {
            m_ok = false;
            return *this;
        }
        std::memcpy(m_p.payload + m_p.len, data, n);
        m_p.len = uint8_t(m_p.len + n);
        return *this;
    }
    // Text plus a terminating 0, cut to fit.
    Writer& cstr(const char* s)
    {
        size_t n = s ? std::strlen(s) : 0;
        size_t room = kMaxPayload - m_p.len;
        if (room == 0)
        {
            m_ok = false;
            return *this;
        }
        if (n > room - 1)
            n = room - 1;
        bytes(s, n);
        return u8(0);
    }
    size_t room() const { return kMaxPayload - m_p.len; }
    bool ok() const { return m_ok; }

private:
    Packet& m_p;
    bool m_ok = true;
};

class Reader
{
public:
    explicit Reader(const Packet& p) : m_data(p.payload), m_len(p.len) {}
    uint8_t u8()
    {
        uint8_t v = 0;
        bytes(&v, 1);
        return v;
    }
    uint16_t u16()
    {
        uint8_t b[2] = {};
        bytes(b, 2);
        return uint16_t(b[0] | (b[1] << 8));
    }
    uint32_t u32()
    {
        uint8_t b[4] = {};
        bytes(b, 4);
        return uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) |
               (uint32_t(b[3]) << 24);
    }
    float f32()
    {
        uint32_t u = u32();
        float v;
        std::memcpy(&v, &u, 4);
        return v;
    }
    double f64()
    {
        uint64_t lo = u32();
        uint64_t hi = u32();
        uint64_t u  = lo | (hi << 32);
        double v;
        std::memcpy(&v, &u, 8);
        return v;
    }
    void bytes(void* out, size_t n)
    {
        if (m_pos + n > m_len)
        {
            m_ok = false;
            std::memset(out, 0, n);
            m_pos = m_len;
            return;
        }
        std::memcpy(out, m_data + m_pos, n);
        m_pos += n;
    }
    // Pointer to a 0-terminated string in the payload (or "" if missing).
    const char* cstr()
    {
        const char* s = reinterpret_cast<const char*>(m_data + m_pos);
        size_t i = m_pos;
        while (i < m_len && m_data[i] != 0)
            i++;
        if (i >= m_len)
        {
            m_ok = false;
            m_pos = m_len;
            return "";
        }
        m_pos = i + 1;
        return s;
    }
    const uint8_t* rest(size_t& n) const
    {
        n = m_len - m_pos;
        return m_data + m_pos;
    }
    bool ok() const { return m_ok; }

private:
    const uint8_t* m_data;
    size_t m_len;
    size_t m_pos = 0;
    bool m_ok    = true;
};

} // namespace ring

#endif // RING_PACKET_H
