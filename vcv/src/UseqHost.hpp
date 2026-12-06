#pragma once
// UseqHost — runs one uSEQ signal engine plus the firmware's JSON wire
// protocol, independent of VCV Rack so it can be tested as a plain program.
//
// Threading contract:
//   * Network side (receive / takeOutbound / pumpEvents) runs on any one
//     non-audio thread. It takes the host lock and may block briefly, e.g.
//     while compiling code.
//   * Audio side (setInputs / tick / outputs) runs on the audio thread.
//     tick() only try_locks: if the network side is busy compiling, the
//     frame is skipped and the previous outputs stay valid.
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

class UseqHost
{
public:
    static constexpr int kMaxCvOut   = 8;
    static constexpr int kMaxGateOut = 8;
    static constexpr int kMaxCvIn    = 8;
    static constexpr int kMaxGateIn  = 8;

    UseqHost();
    ~UseqHost();
    UseqHost(const UseqHost&) = delete;
    UseqHost& operator=(const UseqHost&) = delete;

    // ── Network side ────────────────────────────────────────────────────
    // Feed bytes received from the editor; evaluates any complete requests.
    void receive(const uint8_t* bytes, size_t len);
    // Report queued gate-input edges to the editor (hw-input frames).
    void pumpEvents();
    // Move out everything queued for the editor (JSON lines and binary
    // STREAM frames, in order). Empty if nothing is pending.
    std::string takeOutbound();
    // Drop protocol session state when the editor disconnects.
    void resetSession();

    // ── Patch persistence (any non-audio thread) ────────────────────────
    // The engine's program as ModuLisp forms, in an order that rebuilds it:
    // (define name value) for numbers and data, (defn name [params] body)
    // for functions, (a1 body) etc. for outputs.
    std::vector<std::string> saveState();
    // Clear the engine and evaluate saveState() forms into it. Returns how
    // many forms failed (0 = everything restored).
    int loadState(const std::vector<std::string>& forms);

    // ── Audio side ──────────────────────────────────────────────────────
    // gateIn: true/false levels; cvIn: normalised 0..1 values.
    void setGateIn(int index, bool high);
    void setCvIn(int index, double value);
    // Runs one engine frame at time t (seconds, monotonic). Returns false
    // if the frame was skipped because the network side holds the engine.
    bool tick(double t);
    double cvOut(int index) const;   // engine value of a<index+1>
    bool gateOut(int index) const;   // d<index+1> > 0.5

    // Frames skipped since construction because the engine was busy.
    uint64_t skippedFrames() const { return skipped.load(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    std::mutex mutex;
    std::atomic<uint64_t> skipped{0};
    std::atomic<int> failureMode{0}; // sig::FailureMode, see executor.h
};
