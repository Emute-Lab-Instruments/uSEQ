#include "UseqHost.hpp"

#include "firmware/hardware_io.h"
#include "firmware/serial_protocol.h"
#include "signal_engine/signal_engine.h"

#include <cstring>
#include <mutex>

namespace
{

// GraphBuilder keeps process-wide symbol and form tables, so compiles from
// different module instances must not interleave. Ticks never touch them.
std::mutex& compileMutex()
{
    static std::mutex m;
    return m;
}

std::once_flag symbolsOnce;

constexpr size_t kOutboundCap = 256 * 1024;
constexpr size_t kMaxEdges    = 64;

// hw input slot for each jack (see UseqHost.hpp)
int gateSlot(int i) { return i < 2 ? i : 16 + (i - 2); }
int cvSlot(int i) { return i < 2 ? 8 + i : 22 + (i - 2); }

const char* const kGateIds[UseqHost::kMaxGateIn] = {"in1", "in2", "in3", "in4",
                                                    "in5", "in6", "in7", "in8"};

} // namespace

struct UseqHost::Impl
{
    sig::SignalEngine engine;
    firmware::SerialProtocol serial;

    double inputs[firmware::MAX_HW_INPUTS] = {};
    double outputs[sig::MAX_OUTPUTS]        = {};
    double cellSnapshot[sig::MAX_CELLS]     = {};
    uint32_t cellSnapshotRevision           = 0;
    double workspace[sig::MAX_TOTAL_NODES]  = {};
    sig::TickTransition transition          = {};
    double prevTickTime                     = 0.0;

    // Audio-side input staging (written without the lock, copied in tick).
    double stagedInputs[firmware::MAX_HW_INPUTS] = {};
    bool lastGate[UseqHost::kMaxGateIn]          = {};
    bool gatesInitialised                        = false;

    // Gate edges waiting to be reported by the network side.
    struct Edge
    {
        uint8_t gate;
        bool high;
        uint32_t ms;
    };
    Edge edges[kMaxEdges] = {};
    size_t edgeCount      = 0;

    std::string outbound;
    char codeBuffer[2048] = {};

    static void write(void* ctx, const uint8_t* bytes, size_t len)
    {
        Impl* self = static_cast<Impl*>(ctx);
        // Reserved up front, so appends on the audio thread don't allocate.
        if (self->outbound.size() + len > kOutboundCap)
            return; // editor not draining: drop, like a full USB TX buffer
        self->outbound.append(reinterpret_cast<const char*>(bytes), len);
    }
};

UseqHost::UseqHost() : impl(new Impl)
{
    std::call_once(symbolsOnce, [] { sig::GraphBuilder::init_symbols(); });

    impl->outbound.reserve(kOutboundCap);
    impl->engine.init_defaults();

    impl->serial.engine          = &impl->engine;
    impl->serial.num_serial_outs = 9; // time + s1-s8, as on hardware
    impl->serial.num_serial_ins  = 2; // ain1, ain2 streamed to the editor
    impl->serial.init();
    impl->serial.host_write     = &Impl::write;
    impl->serial.host_write_ctx = impl.get();
}

UseqHost::~UseqHost() = default;

// ── Network side ─────────────────────────────────────────────────────────

void UseqHost::receive(const uint8_t* bytes, size_t len)
{
    std::lock_guard<std::mutex> compileLock(compileMutex());
    std::lock_guard<std::mutex> lock(mutex);
    Impl& h = *impl;

    // The protocol's ring holds 2 KB; feed it in pieces, draining complete
    // requests between pieces, so a large burst is not truncated.
    size_t offset = 0;
    do
    {
        offset += h.serial.rx_inject(bytes + offset, len - offset);

        while (h.serial.has_incoming())
        {
            if (!h.serial.read_command(h.codeBuffer, sizeof(h.codeBuffer)))
                continue; // hello, ping, stream-config, ... handled inside

            const uint32_t n =
                static_cast<uint32_t>(strnlen(h.codeBuffer, sizeof(h.codeBuffer)));
            sig::EvalResult result;
            if (n == 13 && std::memcmp(h.codeBuffer, "(memory-save)", 13) == 0)
            {
                // The patch file holds the module's state in VCV Rack.
                static const char msg[] = "memory-save is not needed in VCV Rack: "
                                          "save the patch instead";
                result.kind        = sig::EvalResult::Error;
                result.text        = msg;
                result.text_length = sizeof(msg) - 1;
            }
            else
            {
                result = sig::eval_cold(h.codeBuffer, n, h.engine);
            }
            h.serial.send_eval_response(result);
        }
    } while (offset < len);

    // set-failure-mode is applied on this thread (thread-local in the
    // executor); remember it so tick() can apply it on the audio thread.
    failureMode = static_cast<int>(sig::get_failure_mode());
}

void UseqHost::pumpEvents()
{
    std::lock_guard<std::mutex> lock(mutex);
    Impl& h = *impl;
    for (size_t i = 0; i < h.edgeCount; i++)
    {
        const Impl::Edge& e = h.edges[i];
        h.serial.send_hw_input("gate", kGateIds[e.gate], e.high ? "pressed" : "released",
                               e.ms);
    }
    h.edgeCount = 0;
}

std::string UseqHost::takeOutbound()
{
    std::lock_guard<std::mutex> lock(mutex);
    std::string out(impl->outbound); // copy keeps the reserved buffer
    impl->outbound.clear();
    return out;
}

void UseqHost::resetSession()
{
    std::lock_guard<std::mutex> lock(mutex);
    impl->serial.init(); // back to pre-hello state, default stream channels
    impl->outbound.clear();
    impl->edgeCount = 0;
}

// ── Audio side ───────────────────────────────────────────────────────────

void UseqHost::setGateIn(int index, bool high)
{
    if (index >= 0 && index < kMaxGateIn)
        impl->stagedInputs[gateSlot(index)] = high ? 1.0 : 0.0;
}

void UseqHost::setCvIn(int index, double value)
{
    if (index >= 0 && index < kMaxCvIn)
        impl->stagedInputs[cvSlot(index)] = value;
}

bool UseqHost::tick(double t)
{
    std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        skipped++;
        return false;
    }
    Impl& h = *impl;
    sig::SignalEngine& engine = h.engine;

    std::memcpy(h.inputs, h.stagedInputs, sizeof(h.inputs));

    // Gate edges for the editor's hardware bindings (wire-protocol §5.10).
    // Rack gates are clean signals, so no debounce is needed.
    const uint32_t ms = static_cast<uint32_t>(t * 1000.0);
    for (int i = 0; i < kMaxGateIn; i++)
    {
        const bool level = h.inputs[gateSlot(i)] > 0.5;
        if (h.gatesInitialised && level != h.lastGate[i] && h.edgeCount < kMaxEdges)
            h.edges[h.edgeCount++] = {static_cast<uint8_t>(i), level, ms};
        h.lastGate[i] = level;
    }
    h.gatesInitialised = true;

    // Time: t is the host's clock (seconds). Mirrors Firmware::tick().
    const double lt                = engine.state.logical_time(t);
    engine.state.current_wall_time = t;
    engine.state.current_time      = lt;
    engine.state.current_dt =
        engine.state.reset_dt_on_next_tick ? 0.0 : lt - h.prevTickTime;

    if (engine.state.is_playing)
    {
        sig::set_failure_mode(static_cast<sig::FailureMode>(failureMode.load()));

        if (h.cellSnapshotRevision != engine.cells.store_revision)
        {
            engine.cells.snapshot_values(h.cellSnapshot, sig::MAX_CELLS);
            h.cellSnapshotRevision = engine.cells.store_revision;
        }

        sig::ExecutionContext ctx;
        ctx.t             = lt;
        ctx.dt            = engine.state.current_dt;
        ctx.cell_values   = h.cellSnapshot;
        ctx.hw_inputs     = h.inputs;
        ctx.data_pool     = engine.cells.data_pool;
        ctx.data_offsets  = engine.cells.data_offsets;
        ctx.data_lengths  = engine.cells.data_lengths;
        ctx.prev_outputs  = engine.pool.prev_output_values;
        ctx.output_values = h.outputs;
        ctx.workspace     = h.workspace;
        ctx.ground_t      = t;
        ctx.advance_state = !engine.state.reset_dt_on_next_tick;

        sig::prepare_tick(engine.pool, ctx, h.transition);
        sig::commit_tick(engine.pool, ctx, h.transition);
        engine.state.reset_dt_on_next_tick = false;
        h.prevTickTime                     = lt;
    }
    // Paused: outputs keep their last values, as on hardware.

    h.serial.m_current_time = lt;
    h.serial.host_time_us   = static_cast<uint64_t>(t * 1e6);
    h.serial.send_stream_data(h.outputs, sig::MAX_OUTPUTS, h.inputs,
                              firmware::MAX_HW_INPUTS);
    return true;
}

double UseqHost::cvOut(int index) const
{
    return (index >= 0 && index < kMaxCvOut) ? impl->outputs[index] : 0.0;
}

bool UseqHost::gateOut(int index) const
{
    return (index >= 0 && index < kMaxGateOut) ? impl->outputs[8 + index] > 0.5 : false;
}
