#include "UseqExpander.hpp"

#include "ring/ring_node.h"
#include "ring/ring_router.h"

#include <chrono>

UseqExpander::UseqExpander() : node(new ring::RingNode)
{
    node->init(ring::Role::Expander, 0, ring::kProductMini8o, kOutputs);
}

UseqExpander::~UseqExpander() { stopWorker(); }

// ── Audio thread ─────────────────────────────────────────────────────────

void UseqExpander::setLink(ring::ILinkPort* l, uint32_t uid)
{
    if (node->uid() != uid)
    {
        // Keep the range across a new identity (e.g. after loading a patch).
        const uint8_t first = node->first();
        node->init(ring::Role::Expander, uid, ring::kProductMini8o, kOutputs);
        node->set_first(first);
    }
    link = l;
    node->set_link(l);
}

void UseqExpander::poll(double localUs)
{
    const int restored = pendingFirst.exchange(-1);
    if (restored >= 0)
        node->set_first(uint8_t(restored));

    node->poll(localUs);
    ringNow = node->time().ring_now(localUs);
    firstOut   = node->first();
    pos        = node->position() == ring::kUnknownPos ? 0 : node->position();
    clashFlag  = node->clash();
    linkedFlag = node->linked(localUs);

    std::unique_lock<std::mutex> lock(mbox, std::try_to_lock);
    if (!lock.owns_lock())
        return;
    bool newJobs = false;
    ring::CodeJob job;
    while (jobs.size() < 64 && node->pop_code(job))
    {
        jobs.push_back({job.request, job.apply_at, std::string(job.text, job.length)});
        newJobs = true;
    }
    // Answers: diagnostics first, then the result that completes them.
    while (!answers.empty())
    {
        Answer& a = answers.front();
        while (!a.outcome.diagnostics.empty())
        {
            const UseqEngine::Diagnostic& d = a.outcome.diagnostics.front();
            if (!node->send_diag(a.request, d.severity, d.category, d.start, d.length,
                                 d.message.c_str(), d.suggestion.c_str()))
                return; // send queue full: carry on next sample
            a.outcome.diagnostics.erase(a.outcome.diagnostics.begin());
        }
        if (!node->send_result(a.request, a.outcome.ok, a.outcome.text.c_str()))
            return;
        answers.pop_front();
    }
    lock.unlock();
    if (newJobs)
        wake.notify_one();
}

bool UseqExpander::tick(double localUs)
{
    ring::TimeFollower& time = node->time();
    const double q = time.ring_now(localUs) - ring::kPlaybackDelayUs;
    double cv[ring::kSharedCv];
    bool gates[ring::kSharedGates];
    node->inputs().cv_at(q, cv);
    node->inputs().gates_at(q, gates);
    for (int i = 0; i < ring::kSharedCv; i++)
        eng.setCvIn(i, cv[i]);
    for (int i = 0; i < ring::kSharedGates; i++)
        eng.setGateIn(i, gates[i]);
    return eng.tickFollowing(localUs * 1e-6, time.logical_now(localUs), time.playing());
}

// ── Compiling ────────────────────────────────────────────────────────────

int UseqExpander::service()
{
    int ran = 0;
    for (;;)
    {
        Job job;
        {
            std::lock_guard<std::mutex> lock(mbox);
            if (jobs.empty())
                return ran;
            const double now = ringNow.load();
            if (ring::unwrap_time(jobs.front().applyAt, now) > now)
                return ran; // not due yet
            job = std::move(jobs.front());
            jobs.pop_front();
        }

        // (a10 ...) on an expander starting at a9 is its local (a2 ...).
        std::string local(job.text.size() + 8, '\0');
        size_t headEnd = 0;
        int delta      = 0;
        const size_t n = ring::localise_output_head(
            job.text.data(), job.text.size(), uint8_t(firstOut.load()), kOutputs, &local[0],
            local.size(), &headEnd, &delta);
        UseqEngine::Outcome out = eng.eval(local.data(), n);

        // Positions back into the text the main module sent.
        for (UseqEngine::Diagnostic& d : out.diagnostics)
        {
            if (d.start >= headEnd)
                d.start = uint16_t(d.start + delta);
            else if (d.start + d.length > headEnd)
                d.length = uint16_t(d.length + delta);
        }
        {
            std::lock_guard<std::mutex> lock(mbox);
            answers.push_back({job.request, std::move(out)});
        }
        ran++;
    }
}

void UseqExpander::startWorker()
{
    if (worker.joinable())
        return;
    stopping = false;
    worker   = std::thread([this] {
        while (!stopping.load())
        {
            service();
            std::unique_lock<std::mutex> lock(mbox);
            // Short waits: due times pass without a notification.
            wake.wait_for(lock, std::chrono::microseconds(500));
        }
    });
}

void UseqExpander::stopWorker()
{
    if (!worker.joinable())
        return;
    stopping = true;
    wake.notify_all();
    worker.join();
}
