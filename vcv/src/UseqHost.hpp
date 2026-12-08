#pragma once
// UseqHost — the main uSEQ module without VCV Rack: one UseqEngine, the
// firmware's JSON wire protocol for the editor, and the main end of the
// expander ring (uSEQ/src/ring, vcv/docs/mini8o-expander-plan.md).
//
// Threading contract:
//   * Network side (receive / pumpEvents / takeOutbound / resetSession)
//     runs on one non-audio thread. It may block briefly while compiling.
//   * Audio side (setGateIn / setCvIn / ringPoll / tick / outputs) runs on
//     the audio thread and never blocks: ticks try_lock the engine, ring
//     mailboxes are try_locked.
//
// With expanders linked, code for a9 and up goes to the expander that owns
// it, definitions go to every module, and all of a request's code is
// applied at one ring time a few ms ahead so every module switches
// together. The editor gets one response when every module has answered.

#include "UseqEngine.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ring
{
struct ILinkPort;
}

class UseqHost
{
public:
    static constexpr int kMaxCvOut   = UseqEngine::kCvOut;
    static constexpr int kMaxGateOut = UseqEngine::kGateOut;
    static constexpr int kMaxCvIn    = UseqEngine::kCvIn;
    static constexpr int kMaxGateIn  = UseqEngine::kGateIn;

    UseqHost();
    ~UseqHost();
    UseqHost(const UseqHost&) = delete;
    UseqHost& operator=(const UseqHost&) = delete;

    // ── Network side ────────────────────────────────────────────────────
    // Feed bytes received from the editor; evaluates or routes requests.
    void receive(const uint8_t* bytes, size_t len);
    // Report gate edges (hw-input), apply due code, answer finished requests.
    void pumpEvents();
    // Move out everything queued for the editor (JSON lines and binary
    // STREAM frames, in order). Empty if nothing is pending.
    std::string takeOutbound();
    // Drop protocol session state when the editor disconnects.
    void resetSession();

    // ── Patch persistence (any non-audio thread) ────────────────────────
    std::vector<std::string> saveState() { return eng.saveState(); }
    int loadState(const std::vector<std::string>& forms) { return eng.loadState(forms); }

    // ── Audio side ──────────────────────────────────────────────────────
    // Jack values, every sample (shared round the ring) or at least before
    // every tick. gateIn: levels; cvIn: normalised 0..1 values.
    void setGateIn(int index, bool high);
    void setCvIn(int index, double value);
    // One engine frame at time t (seconds, the same clock as ringPoll).
    // Returns false if skipped because the engine was busy.
    bool tick(double t);
    double cvOut(int index) const { return eng.cvOut(index); }
    bool gateOut(int index) const { return eng.gateOut(index); }
    uint64_t skippedFrames() const { return eng.skippedFrames(); }

    // ── Ring (audio thread) ─────────────────────────────────────────────
    // The link to the first expander and from the last (null: no ring).
    void setRingLink(ring::ILinkPort* link, uint32_t uid);
    // Move ring bytes; call every sample with the ring clock in us.
    void ringPoll(double nowUs);
    // Expanders currently in the ring map (any thread).
    int expanderCount() const { return expanders.load(); }

    UseqEngine& engine() { return eng; }

private:
    struct Impl;
    static void onTick(void* ctx, double logicalTime, double wallTime, const double* outputs,
                       size_t outputCount, const double* inputs, size_t inputCount);
    static const char* modulesJson(void* ctx);
    void handleEval(const char* code, size_t n);

    UseqEngine eng;
    std::unique_ptr<Impl> impl;
    std::atomic<int> expanders{0};
    std::atomic<double> ringNow{0.0};
};
