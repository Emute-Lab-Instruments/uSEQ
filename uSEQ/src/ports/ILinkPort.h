#ifndef PORTS_ILINK_PORT_H
#define PORTS_ILINK_PORT_H

#include <cstddef>
#include <cstdint>

namespace ring
{

// One module's side of the expander ring: a byte stream out to the next
// module and a byte stream in from the previous one, like a UART pair.
// Hardware: uart0 TX (CN2) and uart1 RX (CN3). VCV Rack and tests: timed
// in-memory pipes (ring/link_pipe.h). Never blocks.
struct ILinkPort
{
    virtual ~ILinkPort() = default;

    // Bytes the transmitter will take now (free space in its FIFO).
    virtual size_t writable() = 0;
    // Queue up to `length` bytes for sending; returns how many were taken.
    virtual size_t write(const uint8_t* data, size_t length) = 0;
    // Copy out up to `capacity` received bytes; returns how many.
    virtual size_t read(uint8_t* data, size_t capacity) = 0;
    // True when everything written has left the transmitter (FIFO and shift
    // register empty: the RP2350 UART's TXFE and !BUSY). Time packets wait
    // for this so their timestamp is when they really start to go out.
    virtual bool tx_empty() = 0;
    // Line rate, used to estimate transit times.
    virtual uint32_t baud() const = 0;
};

} // namespace ring

#endif // PORTS_ILINK_PORT_H
