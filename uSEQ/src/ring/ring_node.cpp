#include "ring_node.h"

#include <cstring>

namespace ring
{

namespace
{
constexpr size_t kCodeHeader   = 4 + 2 + 1 + 1 + 4; // uid, request, chunk, last, apply_at
// Small chunks, so a chunk ahead of an Inputs packet holds it back at most
// ~1 ms at 1 Mbaud (see kPlaybackDelayUs).
constexpr size_t kCodeChunkMax = 96;
static_assert(kCodeChunkMax <= kMaxPayload - kCodeHeader, "chunk too big");

void copy_text(char* dst, size_t cap, const char* src)
{
    size_t n = std::strlen(src);
    if (n > cap)
        n = cap;
    std::memcpy(dst, src, n);
    dst[n] = 0;
}
} // namespace

void RingNode::init(Role role, uint32_t uid, uint8_t product, uint8_t count)
{
    *this     = RingNode();
    m_role    = role;
    m_uid     = uid;
    m_product = product;
    m_count   = count;
}

void RingNode::set_link(ILinkPort* link)
{
    if (link == m_link)
        return;
    m_link = link;
    // A new link starts clean: half-sent or half-received packets are lost,
    // as on hardware when a cable is replugged.
    m_decoder.reset();
    m_forward.clear();
    m_cur_len = m_cur_pos = 0;
    m_forwarding  = false;
    m_forward_run = 0;
    // The ring may have changed: number the expanders again straight away.
    if (m_role == Role::Main)
    {
        m_next_enum_us = 0.0;
        m_settled      = false;
    }
}

// ── Polling ────────────────────────────────────────────────────────────────

void RingNode::poll(double now_us)
{
    m_now = now_us;
    if (!m_link)
        return;

    // Receive: decode everything; expanders also pass every byte on.
    uint8_t buf[256];
    size_t n;
    while ((n = m_link->read(buf, sizeof(buf))) > 0)
    {
        for (size_t i = 0; i < n; i++)
        {
            if (m_role == Role::Expander && !m_forward.push(&buf[i], 1))
                m_stats.forward_dropped++;
            if (m_decoder.feed(buf[i]))
                handle(m_decoder.packet(), now_us);
        }
    }
    m_stats.packets_in   = m_decoder.stats().packets;
    m_stats.crc_errors   = m_decoder.stats().crc_errors;
    m_stats.frame_errors = m_decoder.stats().frame_errors;

    if (m_role == Role::Main)
        main_timers(now_us);

    // Transmit as much as the link takes.
    size_t room;
    while ((room = m_link->writable()) > 0)
    {
        if (m_cur_pos < m_cur_len)
        {
            size_t k = m_cur_len - m_cur_pos;
            if (k > room)
                k = room;
            m_cur_pos += m_link->write(m_cur + m_cur_pos, k);
            if (m_cur_pos >= m_cur_len)
                m_own_turn = false;
            continue;
        }
        if (m_forwarding)
        {
            if (m_forward.count == 0)
                break; // wait for the rest of the forwarded packet
            uint8_t out[64];
            size_t k = 0;
            bool done = false;
            while (k < room && k < sizeof(out) && m_forward.count > 0)
            {
                const uint8_t b = m_forward.pop();
                out[k++] = b;
                m_forward_run++;
                if (b == 0)
                {
                    done = true;
                    break;
                }
                if (m_forward_run >= kMaxEncoded)
                {
                    // No delimiter for longer than any packet: garbage. End
                    // it here so our own packets aren't held up for ever.
                    if (k < room && k < sizeof(out))
                        out[k++] = 0;
                    done = true;
                    break;
                }
            }
            m_link->write(out, k);
            if (done)
            {
                m_forwarding  = false;
                m_forward_run = 0;
                m_own_turn    = true;
            }
            continue;
        }
        start_next_packet(now_us);
        if (!m_forwarding && m_cur_pos >= m_cur_len)
            break; // nothing to send
    }
}

void RingNode::start_next_packet(double now_us)
{
    const bool own = m_urgent.count > 0 || m_time_due || m_inputs_pending || m_bulk.count > 0;
    const bool fwd = m_forward.count > 0;
    if (fwd && (!own || !m_own_turn))
    {
        m_forwarding  = true;
        m_forward_run = 0;
        return;
    }
    if (!own)
        return;

    auto take_packet = [this](auto& q) {
        m_cur_len = 0;
        while (q.count > 0 && m_cur_len < sizeof(m_cur))
        {
            const uint8_t b    = q.pop();
            m_cur[m_cur_len++] = b;
            if (b == 0)
                break;
        }
        m_cur_pos = 0;
    };

    if (m_time_due)
    {
        // Wait for the transmitter to empty (at most a FIFO's worth, ~0.3 ms
        // at 1 Mbaud) so nothing queued ahead delays the packet.
        if (!m_link->tx_empty())
            return;
        // Stamped as it starts to go out, so the receiver's transit estimate
        // doesn't include time spent waiting in a queue.
        Packet p;
        p.type = PacketType::Time;
        p.src  = kMain;
        p.dst  = kBroadcast;
        p.seq  = m_seq++;
        Writer(p).u32(wire_time(now_us)).f64(m_logical).u8(m_playing ? 1 : 0);
        m_cur_len  = encode(p, m_cur);
        m_cur_pos  = 0;
        m_time_due = false;
    }
    else if (m_urgent.count > 0)
        take_packet(m_urgent);
    else if (m_inputs_pending)
    {
        m_inputs_packet.seq = m_seq++;
        m_cur_len           = encode(m_inputs_packet, m_cur);
        m_cur_pos           = 0;
        m_inputs_pending    = false;
    }
    else
        take_packet(m_bulk);
}

bool RingNode::queue(const Packet& in, bool urgent)
{
    Packet p = in;
    p.seq    = m_seq++;
    p.src    = m_role == Role::Main ? kMain : m_position;
    uint8_t enc[kMaxEncoded];
    const size_t n = encode(p, enc);
    return urgent ? m_urgent.push(enc, n) : m_bulk.push(enc, n);
}

// ── Receiving ──────────────────────────────────────────────────────────────

void RingNode::handle(const Packet& p, double now_us)
{
    if (m_role == Role::Main)
        handle_main(p);
    else
        handle_expander(p, now_us);
}

void RingNode::handle_main(const Packet& p)
{
    if (p.src == kMain)
        return; // our own packet, back from its trip round the ring

    Reader r(p);
    if (p.type == PacketType::EnumReply)
    {
        const uint8_t round = r.u8();
        MapEntry e;
        e.position = r.u8();
        e.uid      = r.u32();
        e.product  = r.u8();
        e.first    = r.u8();
        e.count    = r.u8();
        r.u8(); // flags
        if (!r.ok() || round != m_round)
            return;
        for (int i = 0; i < m_reply_count; i++)
            if (m_replies[i].uid == e.uid)
                return;
        if (m_reply_count < int(sizeof(m_replies) / sizeof(m_replies[0])))
            m_replies[m_reply_count++] = e;
        return;
    }

    if (p.type == PacketType::Result || p.type == PacketType::Diag)
    {
        Reply rep;
        rep.uid     = r.u32();
        rep.request = r.u16();
        if (p.type == PacketType::Result)
        {
            rep.kind = Reply::Kind::Result;
            rep.ok   = r.u8() != 0;
            copy_text(rep.text, kMaxReplyText, r.cstr());
        }
        else
        {
            rep.kind     = Reply::Kind::Diag;
            rep.severity = r.u8();
            rep.category = r.u8();
            rep.start    = r.u16();
            rep.length   = r.u16();
            copy_text(rep.text, kMaxReplyText, r.cstr());
            copy_text(rep.suggestion, kMaxReplyText, r.cstr());
        }
        const size_t cap = sizeof(m_reply_q) / sizeof(m_reply_q[0]);
        if (m_reply_count_q == cap)
        {
            m_stats.replies_dropped++;
            return;
        }
        m_reply_q[(m_reply_head + m_reply_count_q) % cap] = rep;
        m_reply_count_q++;
    }
}

void RingNode::handle_expander(const Packet& p, double now_us)
{
    Reader r(p);
    switch (p.type)
    {
    case PacketType::EnumRequest:
    {
        const uint8_t round = r.u8();
        // The replies seen since the last request came from the expanders
        // before this one.
        m_position = uint8_t(m_seen_count + 1);
        m_seen_count = 0;
        Packet reply;
        reply.type = PacketType::EnumReply;
        reply.dst  = kMain;
        Writer(reply)
            .u8(round)
            .u8(m_position)
            .u32(m_uid)
            .u8(m_product)
            .u8(m_first)
            .u8(m_count)
            .u8(m_clash ? 1 : 0);
        queue(reply, true);
        break;
    }
    case PacketType::EnumReply:
    {
        r.u8();
        r.u8();
        const uint32_t uid = r.u32();
        if (uid == m_uid)
            break;
        for (int i = 0; i < m_seen_count; i++)
            if (m_seen[i] == uid)
                return;
        if (m_seen_count < int(sizeof(m_seen) / sizeof(m_seen[0])))
            m_seen[m_seen_count++] = uid;
        break;
    }
    case PacketType::Assign:
    {
        const uint32_t uid  = r.u32();
        const uint8_t first = r.u8();
        const uint8_t flags = r.u8();
        if (r.ok() && uid == m_uid)
        {
            m_first = first;
            m_clash = (flags & 1) != 0;
        }
        break;
    }
    case PacketType::Code:
    {
        const uint32_t uid     = r.u32();
        const uint16_t request = r.u16();
        const uint8_t chunk    = r.u8();
        const uint8_t last     = r.u8();
        const uint32_t apply   = r.u32();
        size_t n;
        const uint8_t* text = r.rest(n);
        if (!r.ok() || (uid != 0 && uid != m_uid))
            break;
        if (chunk == 0)
        {
            if (m_assembling_active)
                m_stats.code_dropped++;
            m_assembling_active   = true;
            m_assembling.request  = request;
            m_assembling.apply_at = apply;
            m_assembling.length   = 0;
            m_next_chunk          = 0;
        }
        if (!m_assembling_active || chunk != m_next_chunk ||
            request != m_assembling.request || m_assembling.length + n > kMaxCodeLength)
        {
            if (m_assembling_active)
                m_stats.code_dropped++;
            m_assembling_active = false;
            break;
        }
        std::memcpy(m_assembling.text + m_assembling.length, text, n);
        m_assembling.length = uint16_t(m_assembling.length + n);
        m_next_chunk++;
        if (last)
        {
            m_assembling.text[m_assembling.length] = 0;
            m_assembling_active                    = false;
            const size_t cap = sizeof(m_code_q) / sizeof(m_code_q[0]);
            if (m_code_count == cap)
            {
                m_stats.code_dropped++;
                break;
            }
            m_code_q[(m_code_head + m_code_count) % cap] = m_assembling;
            m_code_count++;
        }
        break;
    }
    case PacketType::Time:
    {
        const uint32_t ring_us = r.u32();
        const double logical   = r.f64();
        const bool playing     = r.u8() != 0;
        if (!r.ok())
            break;
        // Header, payload, CRC, COBS byte and delimiter.
        const size_t encoded = kHeaderSize + p.len + kCrcSize + 2;
        m_time.on_time(ring_us, logical, playing, transit_to_me(encoded), now_us);
        break;
    }
    case PacketType::Inputs:
    {
        const uint32_t ring_us = r.u32();
        float cv[kSharedCv];
        for (int i = 0; i < kSharedCv; i++)
            cv[i] = r.f32();
        if (r.ok())
            m_playback.push_cv(unwrap_time(ring_us, m_time.ring_now(now_us)), cv);
        break;
    }
    case PacketType::Edge:
    {
        const uint32_t ring_us = r.u32();
        const uint8_t gate     = r.u8();
        const uint8_t level    = r.u8();
        if (r.ok())
            m_playback.push_edge(unwrap_time(ring_us, m_time.ring_now(now_us)), gate,
                                 level != 0);
        break;
    }
    default:
        break; // replies from other expanders: just passed on
    }
}

double RingNode::transit_to_me(size_t encoded_bytes) const
{
    const double byte_us = 10.0e6 / double(m_link ? m_link->baud() : 1000000);
    const int hops = m_position == kUnknownPos ? 1 : m_position;
    return double(encoded_bytes) * byte_us + hops * kHopUs;
}

double RingNode::ring_transit_us(size_t encoded_bytes) const
{
    const double byte_us = 10.0e6 / double(m_link ? m_link->baud() : 1000000);
    return double(encoded_bytes) * byte_us + (m_map_size + 1) * kHopUs;
}

// ── Main module ────────────────────────────────────────────────────────────

void RingNode::set_time(double logical, bool playing)
{
    if (playing != m_playing)
        m_time_due = true; // transport changed: tell the expanders now
    else if (playing && m_next_time_us > 0)
    {
        // A jump (rewind, nudge, time offset) also goes out at once.
        const double expected = m_logical;
        if (logical < expected - 1e-3 || logical > expected + 0.05)
            m_time_due = true;
    }
    m_logical = logical;
    m_playing = playing;
}

void RingNode::set_inputs(const float* cv, const bool* gates)
{
    // Gate edges go out at once, stamped now; CV is sampled in main_timers.
    if (m_gates_known)
    {
        for (int i = 0; i < kSharedGates; i++)
        {
            if (gates[i] == m_gates[i])
                continue;
            Packet p;
            p.type = PacketType::Edge;
            p.dst  = kBroadcast;
            Writer(p).u32(wire_time(m_now)).u8(uint8_t(i)).u8(gates[i] ? 1 : 0);
            queue(p, true);
            m_playback.push_edge(m_now, uint8_t(i), gates[i]);
        }
    }
    else
    {
        for (int i = 0; i < kSharedGates; i++)
            m_playback.push_edge(m_now, uint8_t(i), gates[i]);
    }
    std::memcpy(m_gates, gates, sizeof(m_gates));
    m_gates_known = true;

    if (m_now >= m_next_input_us)
    {
        if (m_inputs_pending)
            m_stats.inputs_replaced++;
        m_inputs_packet      = Packet();
        m_inputs_packet.type = PacketType::Inputs;
        m_inputs_packet.src  = kMain;
        m_inputs_packet.dst  = kBroadcast;
        Writer w(m_inputs_packet);
        w.u32(wire_time(m_now));
        for (int i = 0; i < kSharedCv; i++)
            w.f32(cv[i]);
        m_inputs_pending = true;
        m_playback.push_cv(m_now, cv);
        m_next_input_us += kInputPeriodUs;
        if (m_next_input_us <= m_now)
            m_next_input_us = m_now + kInputPeriodUs;
    }
}

void RingNode::main_timers(double now_us)
{
    if (now_us >= m_next_time_us)
    {
        m_time_due     = true;
        m_next_time_us = now_us + kTimePeriodUs;
    }
    if (now_us >= m_next_enum_us)
    {
        finish_round();
        m_round++;
        m_reply_count = 0;
        Packet p;
        p.type = PacketType::EnumRequest;
        p.dst  = kBroadcast;
        Writer(p).u8(m_round);
        queue(p, true);
        m_next_enum_us = now_us + (m_settled ? kEnumSlowUs : kEnumFastUs);
    }
}

void RingNode::finish_round()
{
    if (m_round == 0)
        return; // no request sent yet

    // Sort the replies by position.
    MapEntry sorted[kMaxExpanders * 2];
    int n = 0;
    for (int i = 0; i < m_reply_count; i++)
    {
        MapEntry e = m_replies[i];
        int j      = n++;
        while (j > 0 && sorted[j - 1].position > e.position)
        {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = e;
    }
    bool settled = true;
    for (int i = 0; i < n; i++)
        if (sorted[i].position != i + 1)
            settled = false;
    if (n > kMaxExpanders)
        n = kMaxExpanders; // extras are ignored (and get no range)

    // A range set with assign() wins over what the expander last reported
    // until the expander reports it back.
    for (int i = 0; i < n; i++)
    {
        for (int k = 0; k < m_override_count; k++)
        {
            if (m_overrides[k].uid != sorted[i].uid)
                continue;
            if (sorted[i].first == m_overrides[k].first)
                m_overrides[k] = m_overrides[--m_override_count]; // confirmed
            else
                sorted[i].first = m_overrides[k].first;
            break;
        }
    }

    // Ranges and clashes are only worked out once the order is known.
    if (settled)
    {
        for (int i = 0; i < n; i++)
        {
            MapEntry& e = sorted[i];
            e.clash     = false;
            if (e.first != 0)
            {
                for (int j = 0; j < i; j++)
                {
                    const MapEntry& o = sorted[j];
                    if (o.first != 0 && !o.clash && e.first < o.first + o.count &&
                        o.first < e.first + e.count)
                        e.clash = true;
                }
            }
        }
        for (int i = 0; i < n; i++)
        {
            MapEntry& e = sorted[i];
            if (e.first == 0)
            {
                // Lowest free bank of 8 above a1-a8.
                for (int start = 9; start + e.count - 1 <= 255; start += 8)
                {
                    bool free = true;
                    for (int j = 0; j < n; j++)
                    {
                        const MapEntry& o = sorted[j];
                        if (j != i && o.first != 0 && start < o.first + o.count &&
                            o.first < start + e.count)
                            free = false;
                    }
                    if (free)
                    {
                        e.first = uint8_t(start);
                        break;
                    }
                }
            }
            Packet p;
            p.type = PacketType::Assign;
            p.dst  = kBroadcast;
            Writer(p).u32(e.uid).u8(e.first).u8(e.clash ? 1 : 0);
            queue(p, true);
        }
    }

    for (int i = 0; i < n; i++)
        m_map[i] = sorted[i];
    m_map_size = n;
    m_settled  = settled;
}

const MapEntry* RingNode::find_owner(uint8_t output_number) const
{
    for (int i = 0; i < m_map_size; i++)
    {
        const MapEntry& e = m_map[i];
        if (!e.clash && e.first != 0 && output_number >= e.first &&
            output_number < e.first + e.count)
            return &e;
    }
    return nullptr;
}

bool RingNode::assign(uint32_t uid, uint8_t first)
{
    for (int i = 0; i < m_map_size; i++)
        if (m_map[i].uid == uid)
            m_map[i].first = first;
    int k = 0;
    while (k < m_override_count && m_overrides[k].uid != uid)
        k++;
    if (k == m_override_count && m_override_count < kMaxExpanders * 2)
        m_override_count++;
    if (k < m_override_count)
        m_overrides[k] = MapEntry{uid, 0, 0, first, 0, false};
    Packet p;
    p.type = PacketType::Assign;
    p.dst  = kBroadcast;
    Writer(p).u32(uid).u8(first).u8(0);
    return queue(p, true);
}

bool RingNode::send_code(uint32_t uid, uint16_t request, const char* text, size_t length,
                         uint32_t apply_at)
{
    if (length > kMaxCodeLength)
        return false;
    const size_t chunks = length == 0 ? 1 : (length + kCodeChunkMax - 1) / kCodeChunkMax;

    // All or nothing: check the queue has room for every chunk first.
    uint8_t enc[kMaxEncoded];
    size_t needed = 0;
    for (int pass = 0; pass < 2; pass++)
    {
        for (size_t c = 0; c < chunks; c++)
        {
            const size_t off = c * kCodeChunkMax;
            const size_t n   = length - off < kCodeChunkMax ? length - off : kCodeChunkMax;
            Packet p;
            p.type = PacketType::Code;
            p.src  = kMain;
            p.dst  = kBroadcast;
            p.seq  = m_seq;
            Writer(p)
                .u32(uid)
                .u16(request)
                .u8(uint8_t(c))
                .u8(c + 1 == chunks ? 1 : 0)
                .u32(apply_at)
                .bytes(text + off, n);
            if (pass == 0)
                needed += encode(p, enc);
            else if (!queue(p, false))
                return false; // can't happen after the check
        }
        if (pass == 0 && needed > m_bulk.space())
            return false;
    }
    return true;
}

bool RingNode::pop_reply(Reply& out)
{
    if (m_reply_count_q == 0)
        return false;
    const size_t cap = sizeof(m_reply_q) / sizeof(m_reply_q[0]);
    out              = m_reply_q[m_reply_head];
    m_reply_head     = (m_reply_head + 1) % cap;
    m_reply_count_q--;
    return true;
}

// ── Expander ───────────────────────────────────────────────────────────────

bool RingNode::pop_code(CodeJob& out)
{
    if (m_code_count == 0)
        return false;
    const size_t cap = sizeof(m_code_q) / sizeof(m_code_q[0]);
    out              = m_code_q[m_code_head];
    m_code_head      = (m_code_head + 1) % cap;
    m_code_count--;
    return true;
}

bool RingNode::send_result(uint16_t request, bool ok, const char* text)
{
    Packet p;
    p.type = PacketType::Result;
    p.dst  = kMain;
    Writer(p).u32(m_uid).u16(request).u8(ok ? 1 : 0).cstr(text ? text : "");
    return queue(p, false);
}

bool RingNode::send_diag(uint16_t request, uint8_t severity, uint8_t category,
                         uint16_t start, uint16_t length, const char* message,
                         const char* suggestion)
{
    Packet p;
    p.type = PacketType::Diag;
    p.dst  = kMain;
    char msg[150];
    copy_text(msg, sizeof(msg) - 1, message ? message : "");
    Writer(p)
        .u32(m_uid)
        .u16(request)
        .u8(severity)
        .u8(category)
        .u16(start)
        .u16(length)
        .cstr(msg)
        .cstr(suggestion ? suggestion : "");
    return queue(p, false);
}

} // namespace ring
