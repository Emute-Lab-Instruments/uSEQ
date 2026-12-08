// Native test for a uSEQ main module with Mini8o expanders, linked by
// imitated 1 Mbaud serial links, without VCV Rack
// (vcv/docs/mini8o-expander-plan.md, section 8.2).
//
//   make host-test            (deterministic: compiling is driven by the test)
//   make host-test-tsan       (also with real worker threads, under TSan)

#include "UseqExpander.hpp"
#include "UseqHost.hpp"
#include "ring/link_pipe.h"
#include "ring/ring_streams.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

static int failures = 0;

#define CHECK(cond, ...)                                                        \
    do                                                                          \
    {                                                                           \
        if (!(cond))                                                            \
        {                                                                       \
            failures++;                                                         \
            std::printf("FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond);       \
            std::printf(__VA_ARGS__);                                           \
            std::printf("\n");                                                  \
        }                                                                       \
    } while (0)

static bool has(const std::string& s, const std::string& what)
{
    return s.find(what) != std::string::npos;
}

// A main module and expanders in one ring, stepped sample by sample at
// 48 kHz; engines run at 1 kHz; compiling and the editor's idle work run
// every millisecond, as WsServer's idle loop and the expander workers do.
struct Rig
{
    UseqHost main;
    std::vector<std::unique_ptr<UseqExpander>> exps;
    std::vector<std::unique_ptr<ring::LinkPipe>> pipes;
    std::vector<ring::PipePort> ports;
    std::vector<bool> present;
    double tUs   = 0.0;
    double dtUs  = 1e6 / 48000.0;
    long sample  = 0;
    bool threads = false; // expanders compile on their own threads
    std::string outbound;
    double cv0 = 0.0;     // main module's ain1 jack, per sample
    // The main module's own clock starts later than the shared one (in Rack:
    // samples since the module was added vs. the engine's frame counter).
    double mainOffsetUs = 0.0;

    explicit Rig(int expanders, bool useThreads = false) : threads(useThreads)
    {
        for (int i = 0; i < expanders; i++)
        {
            exps.emplace_back(new UseqExpander);
            present.push_back(true);
        }
        ports.resize(expanders + 1);
        wire();
        if (threads)
            for (auto& e : exps)
                e->startWorker();
        send("{\"type\":\"hello\",\"client\":\"editor\",\"version\":\"1.2.0\","
             "\"requestId\":\"hello\"}");
        outbound += main.takeOutbound();
    }

    ~Rig()
    {
        for (auto& e : exps)
            e->stopWorker();
    }

    // Ring: main, then present expanders in order, back to main.
    void wire()
    {
        std::vector<int> order = {-1};
        for (size_t i = 0; i < exps.size(); i++)
            if (present[i])
                order.push_back(int(i));
        pipes.clear();
        for (size_t k = 0; k < order.size(); k++)
            pipes.emplace_back(new ring::LinkPipe(1000000));
        for (size_t k = 0; k < order.size(); k++)
        {
            ring::PipePort& port = ports[order[k] + 1];
            port.set(pipes[k].get(), pipes[(k + order.size() - 1) % order.size()].get());
            if (order[k] < 0)
            {
                main.setRingLink(nullptr, 1);
                main.setRingLink(&port, 1);
            }
            else
            {
                exps[order[k]]->setLink(nullptr, 100 + order[k]);
                exps[order[k]]->setLink(&port, 100 + order[k]);
            }
        }
        for (size_t i = 0; i < exps.size(); i++)
            if (!present[i])
                exps[i]->setLink(nullptr, 100 + int(i));
    }

    void send(const std::string& json)
    {
        std::string line = json + "\n";
        main.receive(reinterpret_cast<const uint8_t*>(line.data()), line.size());
    }

    void step()
    {
        const bool frame = sample % 48 == 0;
        ports[0].setNow(tUs);
        main.setCvIn(0, cv0);
        main.ringPoll(tUs - mainOffsetUs);
        if (frame)
            main.tick((tUs - mainOffsetUs) * 1e-6);
        for (size_t i = 0; i < exps.size(); i++)
        {
            if (!present[i])
                continue;
            ports[i + 1].setNow(tUs);
            exps[i]->poll(tUs);
            if (frame)
                exps[i]->tick(tUs);
        }
        if (frame)
        {
            main.pumpEvents();
            outbound += main.takeOutbound();
            if (!threads)
                for (auto& e : exps)
                    e->service();
        }
        tUs += dtUs;
        sample++;
    }

    void runMs(double ms)
    {
        const double end = tUs + ms * 1000.0;
        while (tUs < end)
        {
            step();
            if (threads && sample % 48 == 0)
                std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    // Send an eval and run until its response arrives (or 1 s passes).
    std::string eval(const std::string& code, const std::string& id)
    {
        std::string esc;
        for (char c : code)
            esc += c == '"' ? std::string("\\\"") : std::string(1, c);
        outbound.clear();
        send("{\"type\":\"eval\",\"code\":\"" + esc + "\",\"requestId\":\"" + id + "\"}");
        const std::string tag = "\"requestId\":\"" + id + "\"";
        for (int i = 0; i < 48000 && !has(outbound, tag); i++)
        {
            step();
            if (threads && sample % 48 == 0)
                std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        outbound += main.takeOutbound();
        const size_t at = outbound.rfind("{\"type\":\"response\"", outbound.find(tag));
        if (!has(outbound, tag) || at == std::string::npos)
            return "(no response)";
        return outbound.substr(at, outbound.find('\n', at) - at);
    }
};

static void testRanges()
{
    Rig rig(3);
    rig.runMs(800);
    CHECK(rig.main.expanderCount() == 3, "count %d", rig.main.expanderCount());
    for (int i = 0; i < 3; i++)
    {
        CHECK(rig.exps[i]->position() == i + 1, "position %d", rig.exps[i]->position());
        CHECK(rig.exps[i]->first() == 9 + 8 * i, "first %d", rig.exps[i]->first());
        CHECK(rig.exps[i]->linked(), "expander %d not linked", i);
    }

    std::string r = rig.eval("(expanders)", "e1");
    CHECK(has(r, "1: uSEQ-Mini8o a9-a16") && has(r, "3: uSEQ-Mini8o a25-a32"), "%s",
          r.c_str());

    r = rig.eval("(expander-range 2 41)", "e2");
    CHECK(has(r, "\"success\":true") && has(r, "a41-a48"), "%s", r.c_str());
    rig.runMs(1200);
    CHECK(rig.exps[1]->first() == 41, "first %d", rig.exps[1]->first());
    r = rig.eval("(a41 0.7)", "e3");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    rig.runMs(20);
    CHECK(std::fabs(rig.exps[1]->cvOut(0) - 0.7) < 1e-9, "a41=%f", rig.exps[1]->cvOut(0));

    r = rig.eval("(expander-range 1 41)", "e4");
    CHECK(has(r, "\"success\":false") && has(r, "another expander"), "%s", r.c_str());
    r = rig.eval("(expander-range 7 65)", "e5");
    CHECK(has(r, "\"success\":false") && has(r, "no expander"), "%s", r.c_str());

    // hello lists the expanders.
    rig.outbound.clear();
    rig.send("{\"type\":\"hello\",\"client\":\"editor\",\"version\":\"1.2.0\","
             "\"requestId\":\"h2\"}");
    r = rig.main.takeOutbound();
    CHECK(has(r, "\"kind\":\"ring-expander\"") && has(r, "\"range\":\"a41-a48\""), "%s",
          r.c_str());
}

static void testRemoteOutputs()
{
    Rig rig(2);
    rig.runMs(800);
    std::string r = rig.eval("(a1 (sin bar))", "o1");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    r = rig.eval("(a9 (sin bar))", "o2");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    r = rig.eval("(a18 (sin bar))", "o3");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    double worst = 0;
    for (int f = 0; f < 2000; f++)
    {
        rig.runMs(1);
        worst = std::max(worst, std::fabs(rig.main.cvOut(0) - rig.exps[0]->cvOut(0)));
        worst = std::max(worst, std::fabs(rig.main.cvOut(0) - rig.exps[1]->cvOut(1)));
    }
    // (sin bar) moves at most ~3.1/s at 120 bpm: 0.1 ms of time error ~ 3e-4.
    CHECK(worst < 5e-4, "remote (sin bar) differs by %g", worst);
}

static void testSharedDefinitions()
{
    Rig rig(2);
    rig.runMs(800);
    std::string r = rig.eval("(define depth 0.5) (a1 depth) (a9 depth) (a17 depth)", "d1");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    rig.runMs(5);
    CHECK(std::fabs(rig.exps[0]->cvOut(0) - 0.5) < 1e-9, "a9=%f", rig.exps[0]->cvOut(0));
    CHECK(std::fabs(rig.exps[1]->cvOut(0) - 0.5) < 1e-9, "a17=%f", rig.exps[1]->cvOut(0));

    // A redefinition reaches every output in the same frame.
    rig.outbound.clear();
    rig.send("{\"type\":\"eval\",\"code\":\"(define depth 0.4)\",\"requestId\":\"d2\"}");
    long changed[3] = {-1, -1, -1};
    for (int f = 0; f < 200; f++)
    {
        rig.runMs(1);
        const double v[3] = {rig.main.cvOut(0), rig.exps[0]->cvOut(0), rig.exps[1]->cvOut(0)};
        for (int k = 0; k < 3; k++)
            if (changed[k] < 0 && std::fabs(v[k] - 0.4) < 1e-9)
                changed[k] = f;
    }
    CHECK(changed[0] >= 0 && changed[0] == changed[1] && changed[1] == changed[2],
          "changed at frames %ld %ld %ld", changed[0], changed[1], changed[2]);

    // Functions with parameters (the #159 kind of loss would break this).
    r = rig.eval("(defn twice [x] (* x 2)) (a10 (twice 0.2))", "d3");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    rig.runMs(5);
    CHECK(std::fabs(rig.exps[0]->cvOut(1) - 0.4) < 1e-9, "a10=%f", rig.exps[0]->cvOut(1));
}

static void testErrors()
{
    Rig rig(2);
    rig.runMs(800);
    // Error on an expander, placed in the original text.
    std::string r = rig.eval("(a9 (sni bar))", "x1");
    CHECK(has(r, "\"success\":false") && has(r, "\"module\":\"expander-1\"") &&
              has(r, "\"start\":5"),
          "%s", r.c_str());

    // Main part applied, error only on the expander's form.
    r = rig.eval("(a1 0.2) (a10 (oops 1))", "x2");
    CHECK(has(r, "\"success\":false") && has(r, "\"start\":15") &&
              has(r, "\"module\":\"expander-1\""),
          "%s", r.c_str());
    rig.runMs(5);
    CHECK(std::fabs(rig.main.cvOut(0) - 0.2) < 1e-9, "a1=%f", rig.main.cvOut(0));

    // Nobody owns a40.
    r = rig.eval("(a40 1)", "x3");
    CHECK(has(r, "\"success\":false") && has(r, "No module owns a40"), "%s", r.c_str());

    // An expander that stops answering.
    rig.present[1] = false; // stops being polled, links unchanged: silence
    r = rig.eval("(a17 0.5)", "x4");
    CHECK(has(r, "\"success\":false") && has(r, "did not reply"), "%s", r.c_str());
}

static void testInputsAndTime()
{
    Rig rig(2);
    rig.runMs(800);
    std::string r = rig.eval("(a1 ain1) (a2 bar) (a9 ain1) (a10 bar)", "i1");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    double worstIn = 0, worstBar = 0;
    for (int f = 0; f < 1000; f++)
    {
        for (int s = 0; s < 48; s++)
        {
            rig.cv0 = std::fmod(rig.tUs / 1e6, 1.0) * 0.8;
            rig.step();
        }
        if (f > 20 && std::fmod(rig.tUs / 1e6, 1.0) > 0.01)
            worstIn = std::max(worstIn, std::fabs(rig.main.cvOut(0) - rig.exps[0]->cvOut(0)));
        worstBar = std::max(worstBar, std::fabs(rig.main.cvOut(1) - rig.exps[0]->cvOut(1)));
    }
    CHECK(worstIn < 1e-3, "ain1 differs by %g", worstIn);
    CHECK(worstBar < 1e-3, "bar differs by %g", worstBar);

    // Tempo is shared; pause/play run on the main module and travel as time.
    r = rig.eval("(set-bpm 90)", "i2");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    rig.runMs(50);
    r = rig.eval("(useq-pause)", "i3");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    rig.runMs(20);
    const double held = rig.exps[0]->cvOut(1);
    rig.runMs(300);
    CHECK(rig.exps[0]->cvOut(1) == held, "expander kept moving while paused");
    CHECK(std::fabs(rig.main.cvOut(1) - held) < 1e-3, "paused at %f vs %f", rig.main.cvOut(1),
          held);
    rig.eval("(useq-play)", "i4");
    worstBar = 0;
    for (int f = 0; f < 500; f++)
    {
        rig.runMs(1);
        if (f > 10)
            worstBar = std::max(worstBar, std::fabs(rig.main.cvOut(1) - rig.exps[0]->cvOut(1)));
    }
    CHECK(worstBar < 1e-3, "bar after play differs by %g", worstBar);
}

static void testPersistence()
{
    std::vector<std::string> saved;
    {
        Rig rig(1);
        rig.runMs(800);
        rig.eval("(define depth 0.3) (defn half [x] (* x 0.5)) (a9 (half depth)) (a12 beat)",
                 "p1");
        rig.eval("(expander-range 1 17)", "p2");
        rig.runMs(1200);
        saved = rig.exps[0]->saveState();
        CHECK(rig.exps[0]->first() == 17, "first %d", rig.exps[0]->first());
    }
    bool hasOut = false;
    for (const auto& f : saved)
        hasOut = hasOut || has(f, "(a1 (half depth))");
    CHECK(hasOut, "saved forms are local names");

    Rig rig(1);
    rig.exps[0]->restoreFirst(17);
    CHECK(rig.exps[0]->loadState(saved) == 0, "load failed");
    rig.runMs(800);
    CHECK(rig.exps[0]->first() == 17, "restored first %d", rig.exps[0]->first());
    CHECK(std::fabs(rig.exps[0]->cvOut(0) - 0.15) < 1e-9, "a17=%f", rig.exps[0]->cvOut(0));
}

static void testTopology()
{
    Rig rig(3);
    rig.runMs(800);
    rig.eval("(a17 0.6)", "t0");
    // Take the middle expander out: the others keep their ranges.
    rig.present[1] = false;
    rig.wire();
    rig.runMs(800);
    CHECK(rig.main.expanderCount() == 2, "count %d", rig.main.expanderCount());
    CHECK(rig.exps[2]->position() == 2, "position %d", rig.exps[2]->position());
    std::string r = rig.eval("(a17 0.5)", "t1");
    CHECK(has(r, "No module owns a17"), "%s", r.c_str());
    r = rig.eval("(a25 0.5)", "t2");
    CHECK(has(r, "\"success\":true"), "%s", r.c_str());
    // Back in; it keeps its range and code.
    rig.present[1] = true;
    rig.wire();
    rig.runMs(800);
    CHECK(rig.main.expanderCount() == 3, "count %d", rig.main.expanderCount());
    CHECK(rig.exps[1]->first() == 17, "first %d", rig.exps[1]->first());
    CHECK(std::fabs(rig.exps[1]->cvOut(0) - 0.6) < 1e-9, "a17=%f", rig.exps[1]->cvOut(0));
}

static void testSeparateClocks()
{
    Rig rig(2);
    rig.mainOffsetUs = 3.5e6;
    rig.tUs          = 3.6e6;
    rig.runMs(800);
    std::string r = rig.eval("(a9 0.25) (a17 0.5)", "c1");
    CHECK(has(r, "\"success\":true"), "separate clocks: %s", r.c_str());
    rig.runMs(10);
    CHECK(std::fabs(rig.exps[1]->cvOut(0) - 0.5) < 1e-9, "a17=%f", rig.exps[1]->cvOut(0));
}

static void testNoRingUnchanged()
{
    // Without expanders, evals are answered at once as before.
    UseqHost host;
    std::string line = "{\"type\":\"eval\",\"code\":\"(a9 1)\",\"requestId\":\"n1\"}\n";
    host.receive(reinterpret_cast<const uint8_t*>(line.data()), line.size());
    std::string out = host.takeOutbound();
    CHECK(has(out, "\"requestId\":\"n1\"") && has(out, "\"success\":false"), "%s",
          out.c_str());
}

static void testThreads()
{
    Rig rig(2, true);
    rig.runMs(800);
    int ok = 0;
    for (int i = 0; i < 200; i++)
    {
        const std::string code = "(define v " + std::to_string(i % 10) +
                                 ") (a9 (* v 0.1)) (a17 (sin bar)) (a1 v)";
        std::string r = rig.eval(code, "th" + std::to_string(i));
        ok += has(r, "\"success\":true") ? 1 : 0;
    }
    CHECK(ok == 200, "%d of 200 ok", ok);
}

int main(int argc, char** argv)
{
    const bool threadsOnly = argc > 1 && std::strcmp(argv[1], "--threads") == 0;
    if (!threadsOnly)
    {
        testNoRingUnchanged();
        testSeparateClocks();
        testRanges();
        testRemoteOutputs();
        testSharedDefinitions();
        testErrors();
        testInputsAndTime();
        testPersistence();
        testTopology();
    }
    testThreads();

    if (failures)
    {
        std::printf("ring_host_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("ring_host_test: all passed\n");
    return 0;
}
