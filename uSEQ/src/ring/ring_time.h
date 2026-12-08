#ifndef RING_TIME_H
#define RING_TIME_H

// Time on the expander ring.
//
// Ring time is the main module's monotonic clock in microseconds. It goes
// on the wire as the low 32 bits (wraps every ~71 minutes) and is unwrapped
// by the receiver. Logical time (what `bar`, `beat` etc. read) can pause and
// rewind, so Time packets carry both.
//
// TimeFollower runs on an expander: it estimates the offset between its own
// clock and ring time from Time packets, and extrapolates the main module's
// logical time between packets.

#include <cstdint>

namespace ring
{

// Wire value of a ring time.
inline uint32_t wire_time(double ring_us)
{
    return uint32_t(uint64_t(ring_us < 0 ? 0 : ring_us + 0.5) & 0xFFFFFFFFu);
}

// The ring time nearest `near_us` whose low 32 bits are `wire`.
double unwrap_time(uint32_t wire, double near_us);

class TimeFollower
{
public:
    // A Time packet arrived at local time `local_us`. `transit_us` is the
    // estimated time since the main module stamped it.
    void on_time(uint32_t ring_wire, double logical, bool playing, double transit_us,
                 double local_us);

    bool synced() const { return m_synced; }
    // Local time of the last Time packet (for "linked" / free-running).
    double last_packet_local_us() const { return m_last_local; }

    double ring_now(double local_us) const { return local_us + m_offset; }
    double logical_now(double local_us) const;
    bool playing() const { return m_playing; }
    double offset_us() const { return m_offset; }

private:
    bool m_synced           = false;
    double m_offset         = 0.0; // ring time - local time
    double m_anchor_ring    = 0.0; // ring time of the anchor below
    double m_anchor_logical = 0.0;
    bool m_playing          = true;
    double m_last_local     = -1e300;
};

} // namespace ring

#endif // RING_TIME_H
