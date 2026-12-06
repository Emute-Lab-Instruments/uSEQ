// Native test for UseqHost: drives the engine through the editor's JSON
// protocol, exactly as the VCV module does, without Rack.
//
//   make host-test

#include "UseqHost.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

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

static void send(UseqHost& host, const std::string& json)
{
    std::string line = json + "\n";
    host.receive(reinterpret_cast<const uint8_t*>(line.data()), line.size());
}

static std::string eval(UseqHost& host, const std::string& code, const std::string& id)
{
    send(host, "{\"type\":\"eval\",\"code\":\"" + code + "\",\"requestId\":\"" + id + "\"}");
    return host.takeOutbound();
}

static bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) < eps; }

int main()
{
    UseqHost host;

    // ── Handshake ──────────────────────────────────────────────────────
    send(host, "{\"type\":\"hello\",\"client\":\"editor\",\"version\":\"1.2.0\","
               "\"requestId\":\"r1\"}");
    std::string out = host.takeOutbound();
    CHECK(out.find("\"requestId\":\"r1\"") != std::string::npos, "%s", out.c_str());
    CHECK(out.find("\"mode\":\"json\"") != std::string::npos, "%s", out.c_str());
    CHECK(out.find("\"target\":\"vcv_rack\"") != std::string::npos, "%s", out.c_str());

    // ── Constant outputs and extended inputs ───────────────────────────
    out = eval(host, "(a1 0.25)", "r2");
    CHECK(out.find("\"success\":true") != std::string::npos, "%s", out.c_str());
    eval(host, "(d1 1)", "r3");
    out = eval(host, "(a2 ain3)", "r4");
    CHECK(out.find("\"success\":true") != std::string::npos, "ain3: %s", out.c_str());
    out = eval(host, "(a3 in5)", "r5");
    CHECK(out.find("\"success\":true") != std::string::npos, "in5: %s", out.c_str());
    out = eval(host, "(a5 ain8)", "r5b");
    CHECK(out.find("\"success\":true") != std::string::npos, "ain8: %s", out.c_str());
    out = eval(host, "(a6 ain9)", "r5c");
    CHECK(out.find("\"success\":false") != std::string::npos, "ain9 accepted: %s",
          out.c_str());
    eval(host, "(a4 beat)", "r6");
    eval(host, "(d8 1)", "r6b");

    host.setCvIn(2, 0.7);     // ain3
    host.setGateIn(4, true);  // in5
    host.setCvIn(7, 0.125);   // ain8
    double t = 0.0;
    for (int i = 0; i < 10; i++)
        CHECK(host.tick(t += 0.001), "tick %d skipped", i);

    CHECK(near(host.cvOut(0), 0.25), "a1=%f", host.cvOut(0));
    CHECK(host.gateOut(0), "d1 low");
    CHECK(near(host.cvOut(1), 0.7), "a2=%f", host.cvOut(1));
    CHECK(near(host.cvOut(2), 1.0), "a3=%f", host.cvOut(2));
    CHECK(near(host.cvOut(4), 0.125), "a5=%f", host.cvOut(4));
    CHECK(host.gateOut(7), "d8 low");

    // ── Time: beat at 120 BPM is a 0.5 s phasor ────────────────────────
    while (t < 0.25 - 1e-9)
        host.tick(t += 0.001);
    CHECK(std::fabs(host.cvOut(3) - 0.5) < 0.01, "beat at 0.25s = %f", host.cvOut(3));

    // ── Errors come back as failed responses ───────────────────────────
    out = eval(host, "(a1 (nosuchfn 1))", "r7");
    CHECK(out.find("\"requestId\":\"r7\"") != std::string::npos, "%s", out.c_str());
    CHECK(out.find("\"success\":false") != std::string::npos, "%s", out.c_str());
    host.tick(t += 0.001);
    CHECK(near(host.cvOut(0), 0.25), "failed eval changed a1: %f", host.cvOut(0));

    // ── Gate edges reach the editor ────────────────────────────────────
    host.takeOutbound();
    host.setGateIn(0, true);
    host.tick(t += 0.001);
    host.pumpEvents();
    out = host.takeOutbound();
    CHECK(out.find("\"hw-input\"") != std::string::npos &&
              out.find("\"in1\"") != std::string::npos,
          "no hw-input for in1");

    // ── Stream frames (time channel on by default, rate-limited) ───────
    host.takeOutbound();
    for (int i = 0; i < 100; i++)
        host.tick(t += 0.001); // 0.1 s
    out = host.takeOutbound();
    size_t frames = 0;
    for (size_t i = 0; i + 10 < out.size(); i++)
        if (out[i] == 0x1f && out[i + 1] == 0x00 && out[i + 2] == 0x01)
            frames++, i += 10;
    CHECK(frames >= 5 && frames <= 15, "%zu time frames in 0.1 s", frames);

    // ── Concurrency: compiles on one thread while ticking on another ───
    {
        std::atomic<bool> done{false};
        std::thread net([&] {
            for (int i = 0; i < 200; i++)
                eval(host, "(a1 (* 0.5 (sin bar)))", "c" + std::to_string(i));
            done = true;
        });
        uint64_t ticks = 0;
        while (!done)
        {
            host.tick(t += 0.001);
            ticks++;
        }
        net.join();
        std::printf("concurrency: %llu ticks, %llu skipped during 200 evals "
                    "(tight loop, so most frames see the lock held)\n",
                    (unsigned long long)ticks, (unsigned long long)host.skippedFrames());
        host.tick(t += 0.001);
        CHECK(std::fabs(host.cvOut(0)) <= 0.5 + 1e-9, "a1=%f", host.cvOut(0));
    }

    // ── Time one compile holds the engine (a frame skip at most) ───────
    {
        const int n = 200;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < n; i++)
            eval(host, "(a1 (* 0.5 (+ 1 (sin (* 3 bar)))))", "e");
        double us = std::chrono::duration<double, std::micro>(
                        std::chrono::steady_clock::now() - start)
                        .count() / n;
        std::printf("eval (compile) holds the engine for %.1f us\n", us);
    }

    // ── Cost per frame, 16 busy outputs ────────────────────────────────
    {
        for (int i = 1; i <= 8; i++)
        {
            char code[96];
            std::snprintf(code, sizeof(code), "(a%d (* 0.5 (+ 1 (sin (* %d bar)))))", i, i);
            eval(host, code, "b");
            std::snprintf(code, sizeof(code), "(d%d (sqr (* %d beat)))", i, i);
            eval(host, code, "b");
        }
        const int n = 200000;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < n; i++)
            host.tick(t += 0.001);
        double us = std::chrono::duration<double, std::micro>(
                        std::chrono::steady_clock::now() - start)
                        .count() / n;
        std::printf("frame cost, 8 cv + 8 gate outputs: %.2f us\n", us);
        host.takeOutbound();
    }

    // ── Patch persistence: save, load into a fresh host ────────────────
    {
        UseqHost a;
        eval(a, "(set-bpm 90)", "p1");
        eval(a, "(define depth 0.4)", "p2");
        eval(a, "(defn half [x] (* 0.5 x))", "p3");
        eval(a, "(a1 (half depth))", "p4");
        eval(a, "(a3 ain1)", "p5");
        eval(a, "(d2 1)", "p6");
        out = eval(a, "(memory-save)", "p7");
        CHECK(out.find("\"success\":true") != std::string::npos, "memory-save: %s",
              out.c_str());
        const std::vector<std::string> forms = a.saveState();
        std::string all;
        for (const auto& f : forms)
            all += f + "\n";
        CHECK(all.find("(defn half [x] (* 0.5 x))") != std::string::npos, "%s", all.c_str());
        CHECK(all.find("(define depth 0.4)") != std::string::npos, "%s", all.c_str());
        CHECK(all.find("(a1 (half depth))") != std::string::npos, "%s", all.c_str());

        UseqHost b;
        eval(b, "(a2 0.9)", "q1"); // must not survive the load
        CHECK(b.loadState(forms) == 0, "loadState failed:\n%s", all.c_str());
        b.setCvIn(0, 0.7);
        b.tick(0.001);
        b.tick(0.002);
        CHECK(near(b.cvOut(0), 0.2), "a1 after load = %f", b.cvOut(0));
        CHECK(near(b.cvOut(1), 0.0), "a2 after load = %f", b.cvOut(1));
        CHECK(near(b.cvOut(2), 0.7), "a3 after load = %f", b.cvOut(2));
        CHECK(b.gateOut(1), "d2 after load");
        b.takeOutbound();
        out = eval(b, "bpm", "q2");
        CHECK(out.find("90") != std::string::npos, "bpm after load: %s", out.c_str());

        // Code still edits normally after a load.
        out = eval(b, "(define depth 0.8)", "q3");
        b.tick(0.003);
        CHECK(near(b.cvOut(0), 0.4), "a1 after redefine = %f", b.cvOut(0));

        // A function saved before one it calls still restores.
        UseqHost c;
        CHECK(c.loadState({"(defn outer [x] (inner x))", "(defn inner [x] (* 2 x))",
                           "(a1 (outer 0.25))"}) == 0, "out-of-order defn");
        c.tick(0.001);
        CHECK(near(c.cvOut(0), 0.5), "a1 via out-of-order defn = %f", c.cvOut(0));

        // A broken form is reported and the rest still loads.
        CHECK(b.loadState({"(a1 (nonsense", "(a2 0.3)"}) == 1, "bad form not counted");
        b.tick(0.004);
        CHECK(near(b.cvOut(0), 0.0), "a1 after bad load = %f", b.cvOut(0));
        CHECK(near(b.cvOut(1), 0.3), "a2 after bad load = %f", b.cvOut(1));
        c.takeOutbound();
        b.takeOutbound();
    }

    if (failures == 0)
        std::printf("host_test: all checks passed\n");
    else
        std::printf("host_test: %d check(s) failed\n", failures);
    return failures == 0 ? 0 : 1;
}
