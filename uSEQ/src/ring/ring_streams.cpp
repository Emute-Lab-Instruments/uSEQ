#include "ring_streams.h"

#include <cstring>

namespace ring
{

void InputPlayback::reset()
{
    m_count      = 0;
    m_newest     = 0;
    m_edge_head  = 0;
    m_edge_count = 0;
    std::memset(m_levels, 0, sizeof(m_levels));
}

void InputPlayback::push_cv(double ring_us, const float* cv)
{
    // Ignore samples older than the newest (out of order or repeated).
    if (m_count > 0 && ring_us <= m_samples[m_newest].t)
        return;
    m_newest = m_count == 0 ? 0 : (m_newest + 1) % kSamples;
    m_samples[m_newest].t = ring_us;
    std::memcpy(m_samples[m_newest].cv, cv, sizeof(m_samples[m_newest].cv));
    if (m_count < kSamples)
        m_count++;
}

void InputPlayback::push_edge(double ring_us, uint8_t gate, bool level)
{
    if (gate >= kSharedGates)
        return;
    if (m_edge_count == kEdges)
    {
        m_edges_dropped++;
        return;
    }
    m_edges[(m_edge_head + m_edge_count) % kEdges] = EdgeEvent{ring_us, gate, level};
    m_edge_count++;
}

void InputPlayback::cv_at(double t_us, double* out)
{
    if (m_count == 0)
    {
        for (int i = 0; i < kSharedCv; i++)
            out[i] = 0.0;
        return;
    }
    // Walk back from the newest sample to the pair around t.
    size_t newer = m_newest;
    for (size_t k = 1; k < m_count; k++)
    {
        const size_t older = (newer + kSamples - 1) % kSamples;
        if (m_samples[older].t <= t_us)
        {
            const Sample& a = m_samples[older];
            const Sample& b = m_samples[newer];
            if (t_us >= b.t)
                break;
            const double f = (t_us - a.t) / (b.t - a.t);
            for (int i = 0; i < kSharedCv; i++)
                out[i] = double(a.cv[i]) + (double(b.cv[i]) - double(a.cv[i])) * f;
            return;
        }
        newer = older;
    }
    // Past the newest: hold it. Before the oldest: use the oldest.
    const Sample& s = t_us >= m_samples[m_newest].t ? m_samples[m_newest] : m_samples[newer];
    for (int i = 0; i < kSharedCv; i++)
        out[i] = double(s.cv[i]);
}

void InputPlayback::gates_at(double t_us, bool* out)
{
    while (m_edge_count > 0 && m_edges[m_edge_head].t <= t_us)
    {
        const EdgeEvent& e = m_edges[m_edge_head];
        m_levels[e.gate]   = e.level;
        m_edge_head        = (m_edge_head + 1) % kEdges;
        m_edge_count--;
    }
    for (int i = 0; i < kSharedGates; i++)
        out[i] = m_levels[i];
}

} // namespace ring
