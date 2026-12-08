#ifndef RING_STREAMS_H
#define RING_STREAMS_H

// The main module's inputs, shared round the expander ring.
//
// CV inputs are sampled at a fixed rate on ring time (kInputPeriodUs) and
// sent as Inputs packets. Gate inputs are sent as Edge packets stamped with
// the time of the change. Every module, the main one included, plays them
// back kPlaybackDelayUs late, so all modules see the same input value at
// the same ring time.

#include <cstddef>
#include <cstdint>

namespace ring
{

constexpr int kSharedCv        = 8;
constexpr int kSharedGates     = 8;
constexpr double kInputPeriodUs  = 2000.0; // 500 Hz
// Interpolating at t - delay needs the sample after it, so the delay must
// cover one input period plus the worst transit (a code chunk ahead of the
// sample, ~1 ms at 1 Mbaud, plus the hops). 2 ms was the first plan; 4 ms
// is the smallest that works at 500 Hz.
constexpr double kPlaybackDelayUs = 4000.0;

class InputPlayback
{
public:
    void push_cv(double ring_us, const float* cv);
    void push_edge(double ring_us, uint8_t gate, bool level);

    // Values at ring time `t_us` (callers pass now - kPlaybackDelayUs). CV is
    // interpolated between samples and held past the newest; gates switch
    // at their edge times. Call with non-decreasing times.
    void cv_at(double t_us, double* out);
    void gates_at(double t_us, bool* out);

    bool has_data() const { return m_count > 0; }
    double newest_time() const { return m_count ? m_samples[m_newest].t : -1.0; }
    uint32_t edges_dropped() const { return m_edges_dropped; }
    void reset();

private:
    static constexpr size_t kSamples = 32;
    static constexpr size_t kEdges   = 64;
    struct Sample
    {
        double t;
        float cv[kSharedCv];
    };
    struct EdgeEvent
    {
        double t;
        uint8_t gate;
        bool level;
    };

    Sample m_samples[kSamples] = {};
    size_t m_newest = 0; // index of the newest sample
    size_t m_count  = 0;

    EdgeEvent m_edges[kEdges] = {};
    size_t m_edge_head  = 0; // next to apply
    size_t m_edge_count = 0;
    bool m_levels[kSharedGates] = {};
    uint32_t m_edges_dropped = 0;
};

} // namespace ring

#endif // RING_STREAMS_H
