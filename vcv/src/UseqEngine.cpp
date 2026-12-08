#include "UseqEngine.hpp"

#include "modulisp/lisp/symbol_intern.h"
#include "firmware/hardware_io.h"
#include "signal_engine/signal_engine.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

std::once_flag symbolsOnce;

// hw input slot for each jack (see UseqEngine.hpp)
int gateSlot(int i) { return i < 2 ? i : 16 + (i - 2); }
int cvSlot(int i) { return i < 2 ? 8 + i : 22 + (i - 2); }

// Shortest decimal text that reads back as exactly `v`.
std::string formatNumber(double v)
{
    char buf[32];
    for (int precision = 15; precision <= 17; precision++)
    {
        std::snprintf(buf, sizeof(buf), "%.*g", precision, v);
        if (std::strtod(buf, nullptr) == v)
            break;
    }
    return buf;
}

// a1-a8 = 0-7, d1-d8 = 8-15, s1-s8 = 16-23 (as firmware/flash_storage.cpp)
std::string outputName(size_t index)
{
    static const char kinds[] = {'a', 'd', 's'};
    if (index >= 24)
        return std::string();
    return std::string(1, kinds[index / 8]) + char('1' + index % 8);
}

} // namespace

std::mutex& UseqEngine::compileMutex()
{
    // GraphBuilder keeps process-wide symbol and form tables, so compiles
    // from different engines must not interleave. Ticks never touch them.
    static std::mutex m;
    return m;
}

struct UseqEngine::Impl
{
    sig::SignalEngine engine;

    double inputs[firmware::MAX_HW_INPUTS] = {};
    double outputs[sig::MAX_OUTPUTS]        = {};
    double cellSnapshot[sig::MAX_CELLS]     = {};
    uint32_t cellSnapshotRevision           = 0;
    double workspace[sig::MAX_TOTAL_NODES]  = {};
    sig::TickTransition transition          = {};
    double prevTickTime                     = 0.0;
    bool followerStarted                    = false;

    // Audio-side input staging (written without the lock, copied in tick).
    double stagedInputs[firmware::MAX_HW_INPUTS] = {};
};

UseqEngine::UseqEngine() : impl(new Impl)
{
    std::call_once(symbolsOnce, [] { sig::GraphBuilder::init_symbols(); });
    impl->engine.init_defaults();
}

UseqEngine::~UseqEngine() = default;

sig::SignalEngine& UseqEngine::raw() { return impl->engine; }

void UseqEngine::captureFailureMode()
{
    failureMode = static_cast<int>(sig::get_failure_mode());
}

void UseqEngine::copyOutcome(const sig::EvalResult& r, Outcome& out) const
{
    out.ok = r.kind != sig::EvalResult::Error;
    if (r.text && r.text_length > 0)
        out.text.assign(r.text, r.text_length);
    else if (r.kind == sig::EvalResult::Number)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%g", r.number);
        out.text = buf;
    }
    for (uint8_t i = 0; i < r.diagnostic_count; i++)
    {
        const sig::Diagnostic& d = r.diagnostics[i];
        Diagnostic c;
        c.severity   = static_cast<uint8_t>(d.severity);
        c.category   = static_cast<uint8_t>(d.category);
        c.start      = d.span_start;
        c.length     = d.span_len;
        c.message    = d.message ? d.message : "";
        c.suggestion = d.suggestion ? d.suggestion : "";
        out.diagnostics.push_back(std::move(c));
    }
}

UseqEngine::Outcome UseqEngine::eval(const char* code, size_t length)
{
    std::lock_guard<std::mutex> compileLock(compileMutex());
    std::lock_guard<std::mutex> lock(engineMutex);
    Outcome out;
    sig::EvalResult r = sig::eval_cold(code, static_cast<uint32_t>(length), impl->engine);
    copyOutcome(r, out);
    captureFailureMode();
    return out;
}

// ── Patch persistence ────────────────────────────────────────────────────

std::vector<std::string> UseqEngine::saveState()
{
    // Reads the process-wide symbol table.
    std::lock_guard<std::mutex> compileLock(compileMutex());
    std::lock_guard<std::mutex> lock(engineMutex);
    const sig::SignalEngine& engine = impl->engine;
    auto& symbols = SymbolIntern::getInstance();

    std::vector<std::string> values, functions, outs;
    for (size_t i = 1; i < sig::MAX_CELLS; i++)
    {
        const sig::Cell& cell = engine.cells.cells[i];
        if (cell.kind == sig::CellKind::Empty || cell.revision == 0)
            continue;
        const std::string name = symbols.getString((sig::SymbolID)i).c_str();
        if (name.empty())
            continue;

        if (cell.kind == sig::CellKind::Number)
        {
            values.push_back("(define " + name + " " + formatNumber(cell.value) + ")");
        }
        else if (cell.kind == sig::CellKind::Data)
        {
            uint16_t length = 0;
            const double* data = engine.cells.get_data_table(cell.data_table_id, length);
            std::string v = "(define " + name + " [";
            for (uint16_t d = 0; data && d < length; d++)
                v += (d ? " " : "") + formatNumber(data[d]);
            values.push_back(v + "])");
        }
        else if (cell.kind == sig::CellKind::Callable)
        {
            const sig::CallableInfo& fn = engine.cells.callables[i];
            const char* body = fn.source_length ? engine.arena.read(fn.source_offset) : nullptr;
            if (!body)
                continue;
            std::string f = "(defn " + name + " [";
            for (uint8_t p = 0; p < fn.param_count; p++)
                f += std::string(p ? " " : "") + symbols.getString(fn.params[p]).c_str();
            functions.push_back(f + "] " + std::string(body, fn.source_length) + ")");
        }
    }
    for (size_t i = 0; i < sig::MAX_OUTPUTS; i++)
    {
        const auto& os = engine.output_sources[i];
        const std::string name = outputName(i);
        const char* body = os.has_source ? engine.arena.read(os.arena_offset) : nullptr;
        if (body && !name.empty())
            outs.push_back("(" + name + " " + std::string(body, os.arena_length) + ")");
    }

    values.insert(values.end(), functions.begin(), functions.end());
    values.insert(values.end(), outs.begin(), outs.end());
    return values;
}

int UseqEngine::loadState(const std::vector<std::string>& forms)
{
    std::lock_guard<std::mutex> compileLock(compileMutex());
    std::lock_guard<std::mutex> lock(engineMutex);
    sig::SignalEngine& engine = impl->engine;

    // Start from an empty session, as the hardware does at boot, so code
    // from before the load does not linger.
    engine.reset_session_storage();
    std::memset(impl->outputs, 0, sizeof(impl->outputs));
    impl->cellSnapshotRevision = ~0u; // re-snapshot cells on the next tick

    // A function may refer to one saved after it, so retry failures while
    // each pass still makes progress.
    std::vector<const std::string*> pending;
    for (const std::string& f : forms)
        pending.push_back(&f);
    size_t before = 0;
    while (!pending.empty() && pending.size() != before)
    {
        before = pending.size();
        std::vector<const std::string*> failed;
        for (const std::string* f : pending)
        {
            sig::EvalResult r = sig::eval_cold(f->data(), (uint32_t)f->size(), engine);
            if (r.kind == sig::EvalResult::Error)
                failed.push_back(f);
        }
        pending.swap(failed);
    }
    return (int)pending.size();
}

// ── Audio side ───────────────────────────────────────────────────────────

void UseqEngine::setGateIn(int index, bool high)
{
    if (index >= 0 && index < kGateIn)
        impl->stagedInputs[gateSlot(index)] = high ? 1.0 : 0.0;
}

void UseqEngine::setCvIn(int index, double value)
{
    if (index >= 0 && index < kCvIn)
        impl->stagedInputs[cvSlot(index)] = value;
}

bool UseqEngine::tick(double t, TickHook hook, void* ctx)
{
    return runFrame(t, 0.0, false, hook, ctx);
}

bool UseqEngine::tickFollowing(double t, double lt, bool isPlaying)
{
    playing = isPlaying;
    return runFrame(t, lt, true, nullptr, nullptr);
}

bool UseqEngine::runFrame(double t, double lt, bool follow, TickHook hook, void* ctx)
{
    std::unique_lock<std::mutex> lock(engineMutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        skipped++;
        return false;
    }
    Impl& h = *impl;
    sig::SignalEngine& engine = h.engine;

    std::memcpy(h.inputs, h.stagedInputs, sizeof(h.inputs));

    bool run;
    if (follow)
    {
        // Time from the main module: the engine's own transport is unused.
        const bool jump = !h.followerStarted || lt < h.prevTickTime;
        engine.state.current_wall_time = t;
        engine.state.current_time      = lt;
        engine.state.current_dt =
            (jump || engine.state.reset_dt_on_next_tick) ? 0.0 : lt - h.prevTickTime;
        h.followerStarted = true;
        run = playing.load();
    }
    else
    {
        // Mirrors Firmware::tick().
        lt = engine.state.logical_time(t);
        engine.state.current_wall_time = t;
        engine.state.current_time      = lt;
        engine.state.current_dt =
            engine.state.reset_dt_on_next_tick ? 0.0 : lt - h.prevTickTime;
        run = engine.state.is_playing;
        playing = run;
    }

    if (run)
    {
        sig::set_failure_mode(static_cast<sig::FailureMode>(failureMode.load()));

        if (h.cellSnapshotRevision != engine.cells.store_revision)
        {
            engine.cells.snapshot_values(h.cellSnapshot, sig::MAX_CELLS);
            h.cellSnapshotRevision = engine.cells.store_revision;
        }

        sig::ExecutionContext ctxe;
        ctxe.t             = lt;
        ctxe.dt            = engine.state.current_dt;
        ctxe.cell_values   = h.cellSnapshot;
        ctxe.hw_inputs     = h.inputs;
        ctxe.data_pool     = engine.cells.data_pool;
        ctxe.data_offsets  = engine.cells.data_offsets;
        ctxe.data_lengths  = engine.cells.data_lengths;
        ctxe.prev_outputs  = engine.pool.prev_output_values;
        ctxe.output_values = h.outputs;
        ctxe.workspace     = h.workspace;
        ctxe.ground_t      = t;
        ctxe.advance_state = !engine.state.reset_dt_on_next_tick;

        sig::prepare_tick(engine.pool, ctxe, h.transition);
        sig::commit_tick(engine.pool, ctxe, h.transition);
        engine.state.reset_dt_on_next_tick = false;
        h.prevTickTime                     = lt;
    }
    // Paused: outputs keep their last values, as on hardware.

    logical = lt;
    wall    = t;
    if (hook)
        hook(ctx, lt, t, h.outputs, sig::MAX_OUTPUTS, h.inputs, firmware::MAX_HW_INPUTS);
    return true;
}

double UseqEngine::cvOut(int index) const
{
    return (index >= 0 && index < kCvOut) ? impl->outputs[index] : 0.0;
}

bool UseqEngine::gateOut(int index) const
{
    return (index >= 0 && index < kGateOut) ? impl->outputs[8 + index] > 0.5 : false;
}

double UseqEngine::input(int slot) const
{
    return (slot >= 0 && slot < (int)firmware::MAX_HW_INPUTS) ? impl->inputs[slot] : 0.0;
}
