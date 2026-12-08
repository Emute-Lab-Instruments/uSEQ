#ifndef RING_LINK_PIPE_H
#define RING_LINK_PIPE_H

// An in-memory stand-in for one serial link of the expander ring (host
// builds only: VCV Rack and native tests).
//
// It behaves like a UART pair at a fixed baud rate: a byte written at time t
// arrives at the far end 10 bit-times after the line is free (8N1), and the
// transmitter takes at most `fifo` bytes ahead of the line, like the RP2350's
// 32-byte UART FIFO. Times are microseconds on a clock both ends share (in
// VCV Rack, the engine's frame counter).
//
// Thread safety: one writer thread and one reader thread (lock-free SPSC).

#include "../ports/ILinkPort.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ring
{

class LinkPipe
{
public:
    explicit LinkPipe(uint32_t baud = 1000000, size_t fifo = 32)
        : m_baud(baud), m_fifo(fifo), m_byte_us(10.0e6 / double(baud))
    {
    }

    uint32_t baud() const { return m_baud; }

    // ── Writer side ───────────────────────────────────────────────────────
    size_t writable(double now_us)
    {
        const double ahead = m_line_free_us - now_us;
        const size_t queued = ahead > 0 ? size_t(std::ceil(ahead / m_byte_us - 1e-9)) : 0;
        size_t n = queued >= m_fifo ? 0 : m_fifo - queued;
        const size_t space = kCapacity - 1 - size();
        return n < space ? n : space;
    }

    size_t write(const uint8_t* data, size_t length, double now_us)
    {
        const size_t n = length < writable(now_us) ? length : writable(now_us);
        size_t head = m_head.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; i++)
        {
            const double start = m_line_free_us > now_us ? m_line_free_us : now_us;
            m_line_free_us     = start + m_byte_us;
            m_slots[head]      = Slot{data[i], m_line_free_us};
            head               = (head + 1) % kCapacity;
        }
        m_head.store(head, std::memory_order_release);
        return n;
    }

    bool tx_empty(double now_us) const { return m_line_free_us <= now_us; }

    // ── Reader side ───────────────────────────────────────────────────────
    size_t read(uint8_t* out, size_t capacity, double now_us)
    {
        size_t tail       = m_tail.load(std::memory_order_relaxed);
        const size_t head = m_head.load(std::memory_order_acquire);
        size_t n          = 0;
        while (n < capacity && tail != head && m_slots[tail].arrive_us <= now_us)
        {
            out[n++] = m_slots[tail].byte;
            tail     = (tail + 1) % kCapacity;
        }
        m_tail.store(tail, std::memory_order_release);
        return n;
    }

    size_t size() const
    {
        const size_t head = m_head.load(std::memory_order_acquire);
        const size_t tail = m_tail.load(std::memory_order_acquire);
        return (head + kCapacity - tail) % kCapacity;
    }

private:
    static constexpr size_t kCapacity = 4096;
    struct Slot
    {
        uint8_t byte;
        double arrive_us;
    };

    uint32_t m_baud;
    size_t m_fifo;
    double m_byte_us;
    double m_line_free_us = 0.0; // writer only
    Slot m_slots[kCapacity]  = {};
    std::atomic<size_t> m_head{0};
    std::atomic<size_t> m_tail{0};
};

// One module's link: transmit into `tx`, receive from `rx`. The owner sets
// the current time before each poll of its RingNode.
class PipePort : public ILinkPort
{
public:
    PipePort() = default;
    PipePort(LinkPipe* tx, LinkPipe* rx) : m_tx(tx), m_rx(rx) {}

    void set(LinkPipe* tx, LinkPipe* rx)
    {
        m_tx = tx;
        m_rx = rx;
    }
    void setNow(double now_us) { m_now = now_us; }

    size_t writable() override { return m_tx ? m_tx->writable(m_now) : 0; }
    size_t write(const uint8_t* data, size_t length) override
    {
        return m_tx ? m_tx->write(data, length, m_now) : 0;
    }
    size_t read(uint8_t* data, size_t capacity) override
    {
        return m_rx ? m_rx->read(data, capacity, m_now) : 0;
    }
    bool tx_empty() override { return m_tx ? m_tx->tx_empty(m_now) : true; }
    uint32_t baud() const override { return m_tx ? m_tx->baud() : 1000000; }

private:
    LinkPipe* m_tx = nullptr;
    LinkPipe* m_rx = nullptr;
    double m_now   = 0.0;
};

} // namespace ring

#endif // RING_LINK_PIPE_H
