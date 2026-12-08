#pragma once
// The expander ring inside VCV Rack.
//
// A uSEQ-VCV module and the uSEQ-Mini8o modules touching it (on either side,
// up to 4) form a ring, in this order: the main module, the expanders to
// its right from nearest to farthest, then the expanders to its left from
// farthest to nearest, and back to the main module. Each link of the ring
// is a LinkPipe behaving like a 1 Mbaud UART (uSEQ/src/ring/link_pipe.h).
//
// The main module works out the ring and makes a new RingGeneration of
// pipes whenever it changes; it hands each expander its place through the
// expander's RingSlot. Expanders pick it up on their own audio thread.
// Pipes are shared_ptr-owned, so a module still holding an old generation
// never touches freed memory.

#include "ring/link_pipe.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

struct RingGeneration
{
    std::vector<std::unique_ptr<ring::LinkPipe>> pipes; // pipe i: ring node i -> i+1

    explicit RingGeneration(size_t nodes)
    {
        for (size_t i = 0; i < nodes; i++)
            pipes.emplace_back(new ring::LinkPipe(1000000));
    }
    size_t size() const { return pipes.size(); }
    ring::LinkPipe* tx(size_t node) { return pipes[node].get(); }
    ring::LinkPipe* rx(size_t node) { return pipes[(node + size() - 1) % size()].get(); }
};

// Owned by each expander; written by the main module's audio thread.
struct RingSlot
{
    std::mutex mutex;
    std::shared_ptr<RingGeneration> generation; // under mutex
    int index = 0;                              // under mutex: ring position
    std::atomic<bool> changed{false};
    // Rack frame at which a main module last claimed this expander.
    std::atomic<int64_t> claimedFrame{-1};
};
