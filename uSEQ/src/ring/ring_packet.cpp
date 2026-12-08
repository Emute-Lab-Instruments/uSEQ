#include "ring_packet.h"

namespace ring
{

uint16_t crc16(const uint8_t* data, size_t length)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < length; i++)
    {
        crc ^= uint16_t(data[i]) << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? uint16_t((crc << 1) ^ 0x1021) : uint16_t(crc << 1);
    }
    return crc;
}

size_t encode(const Packet& p, uint8_t* out)
{
    uint8_t raw[kMaxRaw];
    const size_t payload = p.len > kMaxPayload ? kMaxPayload : p.len;
    raw[0] = uint8_t(p.type);
    raw[1] = p.src;
    raw[2] = p.dst;
    raw[3] = p.seq;
    raw[4] = uint8_t(payload);
    std::memcpy(raw + kHeaderSize, p.payload, payload);
    const size_t body = kHeaderSize + payload;
    const uint16_t crc = crc16(raw, body);
    raw[body]     = uint8_t(crc);
    raw[body + 1] = uint8_t(crc >> 8);
    const size_t n = body + kCrcSize;

    // COBS: each block starts with the distance to the next zero (or 0xFF
    // for a full block of 254 non-zero bytes).
    size_t o        = 0;
    size_t code_pos = o++;
    uint8_t code    = 1;
    for (size_t i = 0; i < n; i++)
    {
        if (raw[i] == 0)
        {
            out[code_pos] = code;
            code_pos      = o++;
            code          = 1;
        }
        else
        {
            out[o++] = raw[i];
            if (++code == 0xFF)
            {
                out[code_pos] = code;
                code_pos      = o++;
                code          = 1;
            }
        }
    }
    out[code_pos] = code;
    out[o++]      = 0;
    return o;
}

void Decoder::reset()
{
    m_len            = 0;
    m_code           = 0;
    m_block_has_zero = false;
    m_overflow       = false;
}

bool Decoder::feed(uint8_t byte)
{
    if (byte == 0)
    {
        const bool empty = m_len == 0 && m_code == 0 && !m_overflow;
        bool ok = false;
        if (!empty)
            ok = finish();
        reset();
        return ok;
    }

    if (m_code == 0)
    {
        // A code byte. The previous block ended in an implied zero unless
        // it was a full 0xFF block (or this is the first block).
        if (m_block_has_zero)
        {
            if (m_len < sizeof(m_raw))
                m_raw[m_len++] = 0;
            else
                m_overflow = true;
        }
        m_code           = uint8_t(byte - 1);
        m_block_has_zero = byte < 0xFF;
        return false;
    }

    if (m_len < sizeof(m_raw))
        m_raw[m_len++] = byte;
    else
        m_overflow = true;
    m_code--;
    return false;
}

bool Decoder::finish()
{
    if (m_overflow || m_code != 0 || m_len < kHeaderSize + kCrcSize)
    {
        m_stats.frame_errors++;
        return false;
    }
    const size_t body = m_len - kCrcSize;
    const uint16_t got = uint16_t(m_raw[body] | (m_raw[body + 1] << 8));
    if (crc16(m_raw, body) != got)
    {
        m_stats.crc_errors++;
        return false;
    }
    const size_t payload = m_raw[4];
    if (payload != body - kHeaderSize || payload > kMaxPayload)
    {
        m_stats.frame_errors++;
        return false;
    }
    m_packet.type = PacketType(m_raw[0]);
    m_packet.src  = m_raw[1];
    m_packet.dst  = m_raw[2];
    m_packet.seq  = m_raw[3];
    m_packet.len  = uint8_t(payload);
    std::memcpy(m_packet.payload, m_raw + kHeaderSize, payload);
    m_stats.packets++;
    return true;
}

} // namespace ring
