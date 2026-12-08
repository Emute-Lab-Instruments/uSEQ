#include "ring_time.h"

#include <cmath>

namespace ring
{

double unwrap_time(uint32_t wire, double near_us)
{
    constexpr double kWrap = 4294967296.0;
    const double base = std::floor(near_us / kWrap) * kWrap;
    double t = base + double(wire);
    if (t - near_us > kWrap / 2)
        t -= kWrap;
    else if (near_us - t > kWrap / 2)
        t += kWrap;
    return t;
}

void TimeFollower::on_time(uint32_t ring_wire, double logical, bool playing,
                           double transit_us, double local_us)
{
    // Before the first packet our best guess of ring time is our own clock
    // (true in VCV Rack, and harmless elsewhere: unwrap only needs to be
    // within ~35 minutes).
    const double near = m_synced ? local_us + m_offset : local_us;
    const double stamped = unwrap_time(ring_wire, near);
    const double ring_at_receive = stamped + transit_us;
    const double sample = ring_at_receive - local_us;

    // Snap on the first packet or after a jump; otherwise smooth out jitter.
    if (!m_synced || std::fabs(sample - m_offset) > 5000.0)
        m_offset = sample;
    else
        m_offset += (sample - m_offset) * 0.125;

    m_anchor_ring    = local_us + m_offset;
    m_anchor_logical = playing ? logical + transit_us * 1e-6 : logical;
    m_playing        = playing;
    m_synced         = true;
    m_last_local     = local_us;
}

double TimeFollower::logical_now(double local_us) const
{
    if (!m_playing)
        return m_anchor_logical;
    return m_anchor_logical + (ring_now(local_us) - m_anchor_ring) * 1e-6;
}

} // namespace ring
