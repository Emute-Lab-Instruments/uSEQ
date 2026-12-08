#pragma once
// UseqExpander — one uSEQ-Mini8o expander without VCV Rack: its own
// UseqEngine plus an expander's end of the ring (uSEQ/src/ring). It takes
// time and the main module's inputs from the ring, compiles code the main
// module sends it, and answers with results and diagnostics.
//
// Threading contract:
//   * Audio thread: setLink / poll / tick / outputs.
//   * Compiling happens in service(), on a worker thread (startWorker) or
//     called directly by tests. Never on the audio thread.
//   * saveState / loadState / restoreFirst: any non-audio thread.

#include "UseqEngine.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ring
{
struct ILinkPort;
class RingNode;
} // namespace ring

class UseqExpander
{
public:
    static constexpr int kOutputs = 8;

    UseqExpander();
    ~UseqExpander();
    UseqExpander(const UseqExpander&) = delete;
    UseqExpander& operator=(const UseqExpander&) = delete;

    // ── Audio thread ────────────────────────────────────────────────────
    // `uid` identifies this expander in the ring (unique per patch).
    void setLink(ring::ILinkPort* link, uint32_t uid);
    // Every sample, with this module's clock in microseconds.
    void poll(double localUs);
    // One engine frame. Returns false if skipped (engine compiling).
    bool tick(double localUs);
    double cvOut(int index) const { return eng.cvOut(index); }

    // State for the panel (any thread).
    bool linked() const { return linkedFlag.load(); }
    int first() const { return firstOut.load(); }      // 0 = no range yet
    int position() const { return pos.load(); }        // 0 = not numbered
    bool clash() const { return clashFlag.load(); }

    // ── Compiling ───────────────────────────────────────────────────────
    void startWorker();
    void stopWorker();
    // Compile due code; returns how many jobs ran.
    int service();

    // ── Persistence (non-audio thread) ──────────────────────────────────
    std::vector<std::string> saveState() { return eng.saveState(); }
    int loadState(const std::vector<std::string>& forms) { return eng.loadState(forms); }
    // A range restored from a save; applied on the next poll.
    void restoreFirst(int first) { pendingFirst = first; }

    UseqEngine& engine() { return eng; }

private:
    struct Job
    {
        uint16_t request;
        uint32_t applyAt;
        std::string text;
    };
    struct Answer
    {
        uint16_t request;
        UseqEngine::Outcome outcome;
    };

    UseqEngine eng;
    std::unique_ptr<ring::RingNode> node;
    ring::ILinkPort* link = nullptr;

    std::mutex mbox;
    std::condition_variable wake;
    std::deque<Job> jobs;
    std::deque<Answer> answers;

    std::atomic<double> ringNow{0.0};
    std::atomic<int> firstOut{0}, pos{0}, pendingFirst{-1};
    std::atomic<bool> clashFlag{false}, linkedFlag{false};

    std::thread worker;
    std::atomic<bool> stopping{false};
};
