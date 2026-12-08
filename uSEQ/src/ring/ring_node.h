#ifndef RING_NODE_H
#define RING_NODE_H

// One module's place in the expander ring.
//
// The ring is one-way: each module receives from the one before it and
// sends to the one after it. The main module is where every packet starts
// and ends: it sends Time, Inputs, Edge, Code, Assign and EnumRequest
// packets, and consumes everything that comes back round (its own packets
// and the expanders' replies). Expanders pass every byte straight on (cut-
// through, so a hop costs about one byte time), read a copy of each packet
// for themselves, and slip their own packets (replies to the main module)
// in between whole packets.
//
// Numbering: the main module sends an EnumRequest every so often; each
// expander answers with an EnumReply. An expander's position is one more
// than the number of other expanders' replies it saw pass in the previous
// round (they come from the expanders before it), so positions settle
// after two rounds with no packet ever being rewritten on the way.
//
// Single-threaded: call everything from one thread (the audio thread in
// VCV Rack, the main loop or an interrupt on hardware). No heap.

#include "../ports/ILinkPort.h"
#include "ring_packet.h"
#include "ring_streams.h"
#include "ring_time.h"

#include <cstddef>
#include <cstdint>

namespace ring
{

constexpr int kMaxExpanders       = 4;
constexpr size_t kMaxCodeLength   = 2048;
constexpr size_t kMaxReplyText    = 200;
constexpr uint8_t kProductMini8o  = 1;
constexpr double kHopUs           = 25.0;     // forwarding delay per module, estimate
constexpr double kTimePeriodUs    = 100000.0; // Time packets, 10 per second
constexpr double kEnumFastUs      = 100000.0; // while the ring is settling
constexpr double kEnumSlowUs      = 500000.0; // once settled
constexpr double kLinkTimeoutUs   = 1000000.0;

enum class Role : uint8_t { Main, Expander };

struct MapEntry
{
    uint32_t uid     = 0;
    uint8_t position = 0;
    uint8_t product  = 0;
    uint8_t first    = 0; // first output number (a9 -> 9); 0 = unassigned
    uint8_t count    = 0;
    bool clash       = false;
};

// Code reassembled on an expander, waiting to be compiled.
struct CodeJob
{
    uint16_t request  = 0;
    uint32_t apply_at = 0; // ring time (wire value) to apply it at
    uint16_t length   = 0;
    char text[kMaxCodeLength + 1] = {};
};

// A reply that reached the main module.
struct Reply
{
    enum class Kind : uint8_t { Result, Diag } kind = Kind::Result;
    uint32_t uid      = 0;
    uint16_t request  = 0;
    bool ok           = true;
    uint8_t severity  = 0;
    uint8_t category  = 0;
    uint16_t start    = 0;
    uint16_t length   = 0;
    char text[kMaxReplyText + 1]       = {}; // result text or message
    char suggestion[kMaxReplyText + 1] = {};
};

class RingNode
{
public:
    struct Stats
    {
        uint32_t packets_in      = 0;
        uint32_t crc_errors      = 0;
        uint32_t frame_errors    = 0;
        uint32_t forward_dropped = 0; // bytes lost to a full forward buffer
        uint32_t inputs_replaced = 0; // Inputs packets replaced before sending
        uint32_t code_dropped    = 0; // code messages lost (bad chunk order, full)
        uint32_t replies_dropped = 0;
    };

    void init(Role role, uint32_t uid, uint8_t product = kProductMini8o, uint8_t count = 8);
    void set_link(ILinkPort* link);
    ILinkPort* link() const { return m_link; }
    Role role() const { return m_role; }
    uint32_t uid() const { return m_uid; }

    // Move bytes in and out. `now_us`: main = ring time; expander = its own
    // clock (in VCV Rack the same clock).
    void poll(double now_us);

    // ── Main module ──────────────────────────────────────────────────────
    // Current logical time and transport, every frame or sample.
    void set_time(double logical, bool playing);
    // The main module's jacks, every sample. Streams CV at kInputPeriodUs and
    // gate edges as they happen, and plays them into own_inputs().
    void set_inputs(const float* cv, const bool* gates);
    InputPlayback& own_inputs() { return m_playback; }

    // Queue code for one expander (uid) or every expander (uid 0). Returns
    // false if it doesn't fit in the send queue right now.
    bool send_code(uint32_t uid, uint16_t request, const char* text, size_t length,
                   uint32_t apply_at);
    // Change an expander's output range (first = 0 clears it).
    bool assign(uint32_t uid, uint8_t first);

    const MapEntry* map() const { return m_map; }
    int map_size() const { return m_map_size; }
    bool settled() const { return m_settled; }
    const MapEntry* find_owner(uint8_t output_number) const;
    bool pop_reply(Reply& out);
    // Time a packet of `encoded_bytes` takes to reach every expander.
    double ring_transit_us(size_t encoded_bytes) const;

    // ── Expander ─────────────────────────────────────────────────────────
    uint8_t position() const { return m_position; }
    uint8_t first() const { return m_first; }
    void set_first(uint8_t first) { m_first = first; } // restored from a save
    bool clash() const { return m_clash; }
    bool linked(double now_us) const
    {
        return m_time.synced() && now_us - m_time.last_packet_local_us() < kLinkTimeoutUs;
    }
    TimeFollower& time() { return m_time; }
    InputPlayback& inputs() { return m_playback; }
    bool pop_code(CodeJob& out);
    bool send_result(uint16_t request, bool ok, const char* text);
    bool send_diag(uint16_t request, uint8_t severity, uint8_t category, uint16_t start,
                   uint16_t length, const char* message, const char* suggestion);

    const Stats& stats() const { return m_stats; }

private:
    // Byte FIFO of encoded packets, sent whole.
    template <size_t N>
    struct ByteQueue
    {
        uint8_t data[N] = {};
        size_t head = 0, count = 0;
        size_t space() const { return N - count; }
        bool push(const uint8_t* b, size_t n)
        {
            if (n > space())
                return false;
            for (size_t i = 0; i < n; i++)
                data[(head + count + i) % N] = b[i];
            count += n;
            return true;
        }
        uint8_t pop()
        {
            uint8_t b = data[head];
            head      = (head + 1) % N;
            count--;
            return b;
        }
        void clear() { head = count = 0; }
    };

    bool queue(const Packet& p, bool urgent);
    void handle(const Packet& p, double now_us);
    void handle_main(const Packet& p);
    void handle_expander(const Packet& p, double now_us);
    void start_next_packet(double now_us);
    void main_timers(double now_us);
    void finish_round();
    double transit_to_me(size_t encoded_bytes) const;

    Role m_role       = Role::Main;
    uint32_t m_uid    = 0;
    uint8_t m_product = kProductMini8o;
    uint8_t m_count   = 8;
    ILinkPort* m_link = nullptr;
    double m_now      = 0.0;
    uint8_t m_seq     = 0;

    Decoder m_decoder;
    Stats m_stats;

    // Transmit: the packet being sent, then forwarded bytes and own queues.
    uint8_t m_cur[kMaxEncoded] = {};
    size_t m_cur_len = 0, m_cur_pos = 0;
    bool m_forwarding      = false; // mid-way through a forwarded packet
    size_t m_forward_run   = 0;     // bytes forwarded since the last 0x00
    bool m_own_turn        = false; // fairness: alternate forward / own
    ByteQueue<4096> m_forward;
    ByteQueue<1024> m_urgent;   // Time, Edge, Enum*, Assign
    ByteQueue<8192> m_bulk;     // Code, Result, Diag
    Packet m_inputs_packet;     // latest Inputs, replaced while waiting
    bool m_inputs_pending = false;
    bool m_time_due       = false;

    // Main: time, inputs, numbering.
    double m_logical      = 0.0;
    bool m_playing        = true;
    double m_next_time_us = 0.0;
    double m_next_input_us = 0.0;
    double m_next_enum_us = 0.0;
    bool m_gates[kSharedGates] = {};
    bool m_gates_known    = false;
    uint8_t m_round       = 0;
    MapEntry m_map[kMaxExpanders];
    int m_map_size        = 0;
    MapEntry m_replies[kMaxExpanders * 2];
    int m_reply_count     = 0;
    bool m_settled        = false;
    MapEntry m_overrides[kMaxExpanders * 2];
    int m_override_count  = 0;
    Reply m_reply_q[32];
    size_t m_reply_head = 0, m_reply_count_q = 0;

    // Expander: numbering, range, code reassembly.
    uint8_t m_position    = kUnknownPos;
    uint8_t m_first       = 0;
    bool m_clash          = false;
    uint32_t m_seen[kMaxExpanders * 2] = {};
    int m_seen_count      = 0;
    CodeJob m_assembling;
    bool m_assembling_active = false;
    uint8_t m_next_chunk  = 0;
    CodeJob m_code_q[4];
    size_t m_code_head = 0, m_code_count = 0;

    InputPlayback m_playback;
    TimeFollower m_time;
};

} // namespace ring

#endif // RING_NODE_H
