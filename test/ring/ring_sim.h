#ifndef TEST_RING_SIM_H
#define TEST_RING_SIM_H

// Deterministic expander-ring simulator: node 0 is the main module, nodes
// 1..n-1 are expanders in ring order. Every link is a timed LinkPipe, so
// byte timing at the chosen baud rate is exact. Expander clocks can drift.

#include "../../uSEQ/src/ring/link_pipe.h"
#include "../../uSEQ/src/ring/ring_node.h"

#include <cmath>
#include <functional>
#include <memory>
#include <vector>

namespace ringsim
{

struct Sim
{
    int size;
    double t_us = 0.0;
    double dt_us;
    std::vector<std::unique_ptr<ring::LinkPipe>> pipes; // pipe i: node i -> i+1
    std::vector<ring::PipePort> ports;
    std::vector<std::unique_ptr<ring::RingNode>> nodes;
    std::vector<double> drift_ppm;  // per node, expander clocks only
    std::vector<bool> present;      // false: unplugged (skipped, link broken)

    float cv[ring::kSharedCv]     = {};
    bool gates[ring::kSharedGates] = {};
    double logical_offset = 0.0;
    bool playing = true;
    // Called every step after polling, for tests to watch nodes.
    std::function<void()> on_step;

    explicit Sim(int expanders, uint32_t baud = 1000000, double sample_rate = 48000.0)
        : size(expanders + 1), dt_us(1e6 / sample_rate)
    {
        for (int i = 0; i < size; i++)
        {
            pipes.emplace_back(new ring::LinkPipe(baud));
            nodes.emplace_back(new ring::RingNode());
            nodes.back()->init(i == 0 ? ring::Role::Main : ring::Role::Expander,
                               i == 0 ? 1000 : 2000 + uint32_t(i));
            drift_ppm.push_back(0.0);
            present.push_back(true);
        }
        ports.resize(size);
        wire();
    }

    ring::RingNode& main() { return *nodes[0]; }
    ring::RingNode& exp(int i) { return *nodes[i]; }

    // Connect present nodes in order (a fresh set of pipes, as when VCV
    // rebuilds the ring after a module is moved).
    void wire()
    {
        std::vector<int> order;
        for (int i = 0; i < size; i++)
            if (present[i])
                order.push_back(i);
        const uint32_t baud = pipes[0]->baud();
        for (auto& p : pipes)
            p.reset(new ring::LinkPipe(baud));
        for (size_t k = 0; k < order.size(); k++)
        {
            const int me   = order[k];
            const int prev = order[(k + order.size() - 1) % order.size()];
            ports[me].set(pipes[me].get(), pipes[prev].get());
            nodes[me]->set_link(nullptr);
            nodes[me]->set_link(&ports[me]);
        }
    }

    double local_us(int i) const { return t_us * (1.0 + drift_ppm[i] * 1e-6); }

    void step()
    {
        for (int i = 0; i < size; i++)
        {
            if (!present[i])
                continue;
            ports[i].setNow(t_us);
            nodes[i]->poll(i == 0 ? t_us : local_us(i));
            if (i == 0)
            {
                main().set_time(t_us * 1e-6 + logical_offset, playing);
                main().set_inputs(cv, gates);
            }
        }
        if (on_step)
            on_step();
        t_us += dt_us;
    }

    void run_us(double us)
    {
        const double end = t_us + us;
        while (t_us < end)
            step();
    }

    // Run until the main module's map lists every present expander, settled.
    bool settle(double max_us = 2e6)
    {
        int want = 0;
        for (int i = 1; i < size; i++)
            want += present[i] ? 1 : 0;
        const double end = t_us + max_us;
        while (t_us < end)
        {
            step();
            if (main().settled() && main().map_size() == want)
            {
                bool assigned = true;
                for (int i = 1; i < size; i++)
                    if (present[i] && exp(i).first() == 0)
                        assigned = false;
                if (assigned)
                    return true;
            }
        }
        return false;
    }
};

} // namespace ringsim

#endif // TEST_RING_SIM_H
