#pragma once
// UseqEngine — one uSEQ signal engine: compile code, run frames, save and
// restore the program. No editor protocol (UseqHost adds that) and no VCV
// Rack dependency, so it can be tested as a plain program.
//
// Threading contract:
//   * eval / saveState / loadState run on any non-audio thread. They take
//     the process-wide compile lock and this engine's lock, and may block
//     briefly while compiling.
//   * setGateIn / setCvIn / tick / tickFollowing / outputs run on the audio
//     thread. Ticks only try_lock: if the engine is compiling, the frame is
//     skipped and the previous outputs stay valid.
//
// Jack-to-engine mapping (USEQ_EXTENDED_INPUTS, graph_builder.cpp):
//   gate in 1-2 -> in1-in2 (slots 0-1)    gate in 3-8 -> in3-in8 (slots 16-21)
//   cv in 1-2   -> ain1-ain2 (slots 8-9)  cv in 3-8   -> ain3-ain8 (slots 22-27)
//   cv out n    -> a<n> (slot n-1)        gate out n  -> d<n> (slot 8+n-1)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sig
{
struct SignalEngine;
struct EvalResult;
} // namespace sig

class UseqEngine
{
public:
    static constexpr int kCvOut   = 8;
    static constexpr int kGateOut = 8;
    static constexpr int kCvIn    = 8;
    static constexpr int kGateIn  = 8;

    // A copied evaluation result: safe to keep after the engine moves on.
    struct Diagnostic
    {
        uint8_t severity = 1; // sig::DiagnosticSeverity
        uint8_t category = 0; // sig::DiagnosticCategory
        uint16_t start   = 0;
        uint16_t length  = 0;
        std::string message, suggestion;
    };
    struct Outcome
    {
        bool ok = true;
        std::string text; // result text or number, as the editor shows it
        std::vector<Diagnostic> diagnostics;
    };

    UseqEngine();
    ~UseqEngine();
    UseqEngine(const UseqEngine&) = delete;
    UseqEngine& operator=(const UseqEngine&) = delete;

    // ── Any non-audio thread ────────────────────────────────────────────
    Outcome eval(const char* code, size_t length);

    // The program as ModuLisp forms, in an order that rebuilds it:
    // (define name value) for numbers and data, (defn name [params] body)
    // for functions, (a1 body) etc. for outputs.
    std::vector<std::string> saveState();
    // Clear the engine and evaluate saveState() forms into it. Returns how
    // many forms failed (0 = everything restored).
    int loadState(const std::vector<std::string>& forms);

    // ── Audio thread ────────────────────────────────────────────────────
    // gateIn: true/false levels; cvIn: normalised 0..1 values.
    void setGateIn(int index, bool high);
    void setCvIn(int index, double value);

    // Called with the engine locked at the end of a successful tick, e.g.
    // to stream values to the editor.
    using TickHook = void (*)(void* ctx, double logicalTime, double wallTime,
                              const double* outputs, size_t outputCount,
                              const double* inputs, size_t inputCount);

    // One frame at wall time t (seconds, monotonic), on this engine's own
    // transport (play / pause / rewind). Returns false if skipped.
    bool tick(double t, TickHook hook = nullptr, void* ctx = nullptr);
    // One frame at a logical time and transport state given from outside
    // (expanders follow the main module's time).
    bool tickFollowing(double t, double logical, bool playing);

    double cvOut(int index) const;   // engine value of a<index+1>
    bool gateOut(int index) const;   // d<index+1> > 0.5
    double input(int slot) const;    // last ticked input value (tests)

    // Transport as of the last tick (any thread).
    double lastLogicalTime() const { return logical.load(); }
    double lastWallTime() const { return wall.load(); }
    bool lastPlaying() const { return playing.load(); }

    // Frames skipped because the engine was busy.
    uint64_t skippedFrames() const { return skipped.load(); }

    // ── For UseqHost (lock held by the caller) ──────────────────────────
    static std::mutex& compileMutex();
    std::mutex& mutex() { return engineMutex; }
    sig::SignalEngine& raw();
    void copyOutcome(const sig::EvalResult& r, Outcome& out) const;
    // set-failure-mode is thread-local in the executor; remember it after
    // an eval so ticks apply it on the audio thread.
    void captureFailureMode();

private:
    bool runFrame(double t, double lt, bool follow, TickHook hook, void* ctx);

    struct Impl;
    std::unique_ptr<Impl> impl;
    std::mutex engineMutex;
    std::atomic<uint64_t> skipped{0};
    std::atomic<int> failureMode{0};
    std::atomic<double> logical{0.0};
    std::atomic<double> wall{0.0};
    std::atomic<bool> playing{true};
};
