// Expander ring library tests (vcv/docs/mini8o-expander-plan.md, 8.1).

#define CATCH_CONFIG_MAIN
#include "../catch.hpp"

#include "../../uSEQ/src/ring/ring_packet.h"
#include "../../uSEQ/src/ring/ring_router.h"
#include "ring_sim.h"

#include <cstring>
#include <random>
#include <string>

using namespace ring;
using ringsim::Sim;

namespace
{

Packet make_packet(PacketType type, size_t len, uint8_t fill)
{
    Packet p;
    p.type = type;
    p.src  = 3;
    p.dst  = 7;
    p.seq  = 42;
    p.len  = uint8_t(len);
    for (size_t i = 0; i < len; i++)
        p.payload[i] = uint8_t(fill == 0xAA ? i * 37 : fill);
    return p;
}

bool same(const Packet& a, const Packet& b)
{
    return a.type == b.type && a.src == b.src && a.dst == b.dst && a.seq == b.seq &&
           a.len == b.len && std::memcmp(a.payload, b.payload, a.len) == 0;
}

std::string route_str(const char* text, const MapEntry* map, int n)
{
    RoutedForm out[16];
    const size_t k = route(text, std::strlen(text), map, n, out, 16);
    std::string s;
    for (size_t i = 0; i < k; i++)
    {
        const char* w = "main";
        switch (out[i].where)
        {
        case Destination::Main: w = "main"; break;
        case Destination::Everyone: w = "all"; break;
        case Destination::Expander: w = "exp"; break;
        case Destination::Command: w = "cmd"; break;
        case Destination::Error: w = "err"; break;
        }
        if (!s.empty())
            s += " | ";
        s += w;
        if (out[i].where == Destination::Expander)
            s += std::to_string(out[i].uid);
        s += ":" + std::string(text + out[i].offset, out[i].length);
    }
    return s;
}

} // namespace

// ── 1. Framing ──────────────────────────────────────────────────────────────

TEST_CASE("Packets round-trip through COBS for every length", "[ring][packet]")
{
    for (uint8_t fill : {uint8_t(0x00), uint8_t(0xFF), uint8_t(0xAA)})
    {
        for (size_t len = 0; len <= kMaxPayload; len++)
        {
            Packet p = make_packet(PacketType::Code, len, fill);
            uint8_t enc[kMaxEncoded];
            const size_t n = encode(p, enc);
            REQUIRE(n <= kMaxEncoded);
            REQUIRE(enc[n - 1] == 0);
            for (size_t i = 0; i + 1 < n; i++)
                REQUIRE(enc[i] != 0);
            Decoder d;
            bool got = false;
            for (size_t i = 0; i < n; i++)
                got = d.feed(enc[i]);
            REQUIRE(got);
            REQUIRE(same(d.packet(), p));
        }
    }
}

TEST_CASE("CRC catches single- and two-bit errors", "[ring][packet]")
{
    Packet p = make_packet(PacketType::Inputs, 36, 0xAA);
    uint8_t raw[kMaxRaw];
    raw[0] = uint8_t(p.type);
    raw[1] = p.src;
    raw[2] = p.dst;
    raw[3] = p.seq;
    raw[4] = p.len;
    std::memcpy(raw + 5, p.payload, p.len);
    const size_t n   = 5 + p.len;
    const uint16_t c = crc16(raw, n);
    for (size_t bit = 0; bit < n * 8; bit++)
    {
        raw[bit / 8] ^= uint8_t(1 << (bit % 8));
        REQUIRE(crc16(raw, n) != c);
        for (size_t bit2 = bit + 1; bit2 < n * 8; bit2 += 7)
        {
            raw[bit2 / 8] ^= uint8_t(1 << (bit2 % 8));
            REQUIRE(crc16(raw, n) != c);
            raw[bit2 / 8] ^= uint8_t(1 << (bit2 % 8));
        }
        raw[bit / 8] ^= uint8_t(1 << (bit % 8));
    }
}

TEST_CASE("Decoder recovers after garbage and truncated packets", "[ring][packet]")
{
    Packet p = make_packet(PacketType::Time, 13, 0xAA);
    uint8_t enc[kMaxEncoded];
    const size_t n = encode(p, enc);

    Decoder d;
    // Half a packet, then a full one.
    for (size_t i = 0; i < n / 2; i++)
        d.feed(enc[i]);
    int got = 0;
    for (size_t i = 0; i < n; i++)
        got += d.feed(enc[i]);
    // The half packet ran into the start of the next: the first delimiter
    // ends a broken frame, so the whole packet is lost, not mangled.
    REQUIRE(got == 0);
    for (size_t i = 0; i < n; i++)
        got += d.feed(enc[i]);
    REQUIRE(got == 1);
    REQUIRE(same(d.packet(), p));

    // 300 non-zero garbage bytes (longer than any packet), then a packet.
    for (int i = 0; i < 300; i++)
        d.feed(uint8_t(1 + i % 200));
    d.feed(0);
    got = 0;
    for (size_t i = 0; i < n; i++)
        got += d.feed(enc[i]);
    REQUIRE(got == 1);
    REQUIRE(d.stats().frame_errors + d.stats().crc_errors >= 2);
}

TEST_CASE("Random bytes never crash the decoder", "[ring][packet]")
{
    std::mt19937 rng(1234);
    Decoder d;
    uint32_t packets = 0;
    for (int i = 0; i < 1000000; i++)
    {
        const uint8_t b = (rng() % 16 == 0) ? 0 : uint8_t(rng());
        packets += d.feed(b);
    }
    // A random frame passing the CRC and length checks is possible but rare.
    REQUIRE(packets < 10);
}

// ── 2-3. Forwarding, numbering, ranges ──────────────────────────────────────

TEST_CASE("Expanders are numbered in ring order and given banks", "[ring][node]")
{
    for (int n = 0; n <= 4; n++)
    {
        Sim sim(n);
        REQUIRE(sim.settle());
        REQUIRE(sim.main().map_size() == n);
        for (int i = 1; i <= n; i++)
        {
            REQUIRE(sim.exp(i).position() == i);
            REQUIRE(sim.main().map()[i - 1].uid == sim.exp(i).uid());
            REQUIRE(sim.exp(i).first() == 9 + 8 * (i - 1));
            REQUIRE_FALSE(sim.exp(i).clash());
        }
    }
}

TEST_CASE("Stored ranges are kept and overlaps flag the later expander", "[ring][node]")
{
    Sim sim(3);
    sim.exp(1).set_first(17);
    sim.exp(2).set_first(17);
    REQUIRE(sim.settle());
    sim.run_us(1.2e6); // let Assign packets arrive
    REQUIRE(sim.exp(1).first() == 17);
    REQUIRE_FALSE(sim.exp(1).clash());
    REQUIRE(sim.exp(2).clash());
    REQUIRE(sim.exp(3).first() == 9); // lowest free bank
    REQUIRE(sim.main().find_owner(20)->uid == sim.exp(1).uid());
    REQUIRE(sim.main().find_owner(9)->uid == sim.exp(3).uid());

    // Move the clashing one with code.
    sim.main().assign(sim.exp(2).uid(), 25);
    sim.run_us(1.2e6);
    REQUIRE(sim.exp(2).first() == 25);
    REQUIRE_FALSE(sim.exp(2).clash());
    REQUIRE(sim.main().find_owner(30)->uid == sim.exp(2).uid());
}

TEST_CASE("Unplugging and replugging an expander updates the map", "[ring][node]")
{
    Sim sim(3);
    REQUIRE(sim.settle());
    const uint32_t uid3 = sim.exp(3).uid();
    sim.present[2] = false;
    sim.wire();
    REQUIRE(sim.settle());
    REQUIRE(sim.main().map_size() == 2);
    REQUIRE(sim.exp(3).position() == 2);
    REQUIRE(sim.main().find_owner(25)->uid == uid3); // keeps its range
    sim.present[2] = true;
    sim.wire();
    REQUIRE(sim.settle());
    REQUIRE(sim.main().map_size() == 3);
    REQUIRE(sim.exp(2).position() == 2);
}

TEST_CASE("Code reaches only its expander; broadcasts reach all once", "[ring][node]")
{
    Sim sim(4);
    REQUIRE(sim.settle());
    const char* text = "(a17 (sin bar))";
    REQUIRE(sim.main().send_code(sim.exp(2).uid(), 7, text, std::strlen(text), 0));
    REQUIRE(sim.main().send_code(0, 8, "(define x 1)", 12, 0));
    sim.run_us(20000);
    for (int i = 1; i <= 4; i++)
    {
        CodeJob job;
        if (i == 2)
        {
            REQUIRE(sim.exp(i).pop_code(job));
            REQUIRE(job.request == 7);
            REQUIRE(std::string(job.text) == text);
        }
        REQUIRE(sim.exp(i).pop_code(job));
        REQUIRE(job.request == 8);
        REQUIRE(std::string(job.text) == "(define x 1)");
        REQUIRE_FALSE(sim.exp(i).pop_code(job));
    }
}

TEST_CASE("Long code is split into chunks and put back together", "[ring][node]")
{
    Sim sim(2);
    REQUIRE(sim.settle());
    std::string text = "(do";
    while (text.size() < 1900)
        text += " (define v" + std::to_string(text.size()) + " 0.5)";
    text += ")";
    REQUIRE(sim.main().send_code(sim.exp(2).uid(), 1, text.data(), text.size(), 0));
    sim.run_us(40000);
    CodeJob job;
    REQUIRE(sim.exp(2).pop_code(job));
    REQUIRE(std::string(job.text, job.length) == text);
}

TEST_CASE("Replies come back to the main module", "[ring][node]")
{
    Sim sim(3);
    REQUIRE(sim.settle());
    REQUIRE(sim.exp(1).send_diag(5, 1, 2, 4, 3, "Unknown name 'sni'", "Try: sin"));
    REQUIRE(sim.exp(1).send_result(5, false, ""));
    REQUIRE(sim.exp(3).send_result(5, true, "ok"));
    sim.run_us(10000);
    Reply r;
    int results = 0, diags = 0;
    while (sim.main().pop_reply(r))
    {
        if (r.kind == Reply::Kind::Diag)
        {
            diags++;
            REQUIRE(r.uid == sim.exp(1).uid());
            REQUIRE(std::string(r.text) == "Unknown name 'sni'");
            REQUIRE(std::string(r.suggestion) == "Try: sin");
            REQUIRE(r.start == 4);
            REQUIRE(r.length == 3);
        }
        else
        {
            results++;
            REQUIRE(r.ok == (r.uid == sim.exp(3).uid()));
        }
    }
    REQUIRE(results == 2);
    REQUIRE(diags == 1);
}

// ── 4. Load ─────────────────────────────────────────────────────────────────

TEST_CASE("Inputs keep flowing while code is sent; link use is as planned", "[ring][node]")
{
    Sim sim(4);
    REQUIRE(sim.settle());

    // Watch the last expander's input samples arrive.
    double last = -1, worst_gap = 0;
    int samples = 0;
    sim.on_step = [&] {
        const double t = sim.exp(4).inputs().newest_time();
        if (t != last)
        {
            if (last >= 0)
                worst_gap = std::max(worst_gap, (t - last) / 1000.0);
            last = t;
            samples++;
        }
    };
    const double start = sim.t_us;
    std::string big(2000, 'x');
    big = "(a33 " + big.substr(0, 1990) + ")";
    bool sent = false;
    while (sim.t_us < start + 200000)
    {
        if (!sent && sim.t_us > start + 50000)
            sent = sim.main().send_code(sim.exp(4).uid(), 9, big.data(), big.size(), 0);
        sim.step();
    }
    REQUIRE(sent);
    CodeJob job;
    REQUIRE(sim.exp(4).pop_code(job));
    REQUIRE(job.length == big.size());
    // Samples every 2 ms; a code chunk can hold one back by ~2.4 ms.
    REQUIRE(worst_gap < 3.5);
    REQUIRE(samples > 90);
}

// ── 5-6. Routing ────────────────────────────────────────────────────────────

TEST_CASE("Forms are routed by output and kind", "[ring][router]")
{
    MapEntry map[2];
    map[0].uid = 11; map[0].position = 1; map[0].first = 9;  map[0].count = 8;
    map[1].uid = 22; map[1].position = 2; map[1].first = 17; map[1].count = 8;

    CHECK(route_str("(a1 (sin bar))", map, 2) == "main:(a1 (sin bar))");
    CHECK(route_str("(d3 1)", map, 2) == "main:(d3 1)");
    CHECK(route_str("(a9 bar)", map, 2) == "exp11:(a9 bar)");
    CHECK(route_str("(a24 bar)", map, 2) == "exp22:(a24 bar)");
    CHECK(route_str("(a25 bar)", map, 2) == "err:(a25 bar)");
    CHECK(route_str("(d9 1)", map, 2) == "err:(d9 1)");
    CHECK(route_str("(define x 1)", map, 2) == "all:(define x 1)");
    CHECK(route_str("(defn f [x] (* x 2))", map, 2) == "all:(defn f [x] (* x 2))");
    CHECK(route_str("(set-bpm 90)", map, 2) == "all:(set-bpm 90)");
    CHECK(route_str("(useq-pause)", map, 2) == "main:(useq-pause)");
    CHECK(route_str("(+ 1 2)", map, 2) == "main:(+ 1 2)");
    CHECK(route_str("bar", map, 2) == "main:bar");
    CHECK(route_str("(expanders)", map, 2) == "cmd:(expanders)");
    CHECK(route_str("(expander-range 1 9)", map, 2) == "cmd:(expander-range 1 9)");
    CHECK(route_str("(a1 0.2) ; comment (a9 x)\n(a9 0.3)", map, 2) ==
          "main:(a1 0.2) | exp11:(a9 0.3)");
    CHECK(route_str("(a1 \"(a9\") (a9 [1 2 (3)])", map, 2) ==
          "main:(a1 \"(a9\") | exp11:(a9 [1 2 (3)])");
    CHECK(route_str("(do (define x 1) (a9 x) (a2 x))", map, 2) ==
          "all:(define x 1) | exp11:(a9 x) | main:(a2 x)");
    CHECK(route_str("(do (a1 1) (a2 2))", map, 2) == "main:(do (a1 1) (a2 2))");
    CHECK(route_str("(a1 (sin bar)", map, 2) == "main:(a1 (sin bar)");
}

TEST_CASE("Output heads are renamed to local names", "[ring][router]")
{
    char out[64];
    size_t head_end;
    int delta;
    size_t n = localise_output_head("(a9 bar)", 8, 9, 8, out, sizeof(out), &head_end, &delta);
    CHECK(std::string(out, n) == "(a1 bar)");
    CHECK(delta == 0);
    CHECK(head_end == 3);
    n = localise_output_head("( a10 (oops))", 13, 9, 8, out, sizeof(out), &head_end, &delta);
    CHECK(std::string(out, n) == "( a2 (oops))");
    CHECK(delta == 1);
    CHECK(head_end == 4);
    n = localise_output_head("(define x 1)", 12, 9, 8, out, sizeof(out), &head_end, &delta);
    CHECK(std::string(out, n) == "(define x 1)");
    CHECK(delta == 0);
}

// ── 7. Time ─────────────────────────────────────────────────────────────────

TEST_CASE("Expanders follow the main module's time", "[ring][time]")
{
    for (double ppm : {0.0, 100.0, -100.0})
    {
        Sim sim(4);
        for (int i = 1; i <= 4; i++)
            sim.drift_ppm[i] = ppm * (i % 2 ? 1 : -1);
        REQUIRE(sim.settle());
        double worst = 0;
        sim.on_step = [&] {
            const double main_logical = sim.t_us * 1e-6 + sim.logical_offset;
            for (int i = 1; i <= 4; i++)
            {
                const double l = sim.exp(i).time().logical_now(sim.local_us(i));
                worst = std::max(worst, std::fabs(l - main_logical));
            }
        };
        sim.run_us(3e6);
        CHECK(worst < 1e-4); // 0.1 ms

        // Pause, rewind and play.
        sim.on_step = nullptr;
        sim.playing = false;
        sim.run_us(5000);
        const double held = sim.exp(3).time().logical_now(sim.local_us(3));
        sim.run_us(50000);
        CHECK(sim.exp(3).time().logical_now(sim.local_us(3)) == held);
        sim.logical_offset = -sim.t_us * 1e-6; // rewind to 0
        sim.playing = true;
        sim.run_us(5000);
        CHECK(std::fabs(sim.exp(3).time().logical_now(sim.local_us(3)) -
                        (sim.t_us * 1e-6 + sim.logical_offset)) < 1e-4);
    }
}

TEST_CASE("An expander without time packets stops being linked", "[ring][time]")
{
    Sim sim(2);
    REQUIRE(sim.settle());
    REQUIRE(sim.exp(2).linked(sim.local_us(2)));
    sim.present[0] = false; // main module removed: the ring stops
    sim.wire();
    sim.run_us(1.5e6);
    REQUIRE_FALSE(sim.exp(2).linked(sim.local_us(2)));
    // Its clock keeps running.
    const double a = sim.exp(2).time().logical_now(sim.local_us(2));
    sim.run_us(100000);
    REQUIRE(sim.exp(2).time().logical_now(sim.local_us(2)) > a + 0.09);
}

// ── 9. Inputs ───────────────────────────────────────────────────────────────

TEST_CASE("Inputs play back 2 ms late, the same on every module", "[ring][inputs]")
{
    Sim sim(3);
    REQUIRE(sim.settle());
    double worst_cv = 0;
    int gate_mismatch = 0;
    bool checking = false;
    sim.on_step = [&] {
        if (!checking)
            return;
        const double q = sim.t_us - kPlaybackDelayUs;
        double main_cv[kSharedCv];
        bool main_g[kSharedGates];
        sim.main().own_inputs().cv_at(q, main_cv);
        sim.main().own_inputs().gates_at(q, main_g);
        // The ramp's true value 2 ms ago.
        worst_cv = std::max(worst_cv, std::fabs(main_cv[1] - (q / 1e6)));
        for (int i = 1; i <= 3; i++)
        {
            double cv[kSharedCv];
            bool g[kSharedGates];
            const double eq = sim.exp(i).time().ring_now(sim.local_us(i)) - kPlaybackDelayUs;
            sim.exp(i).inputs().cv_at(eq, cv);
            sim.exp(i).inputs().gates_at(eq, g);
            worst_cv = std::max(worst_cv, std::fabs(cv[1] - main_cv[1]));
            if (g[2] != main_g[2])
                gate_mismatch++;
        }
    };
    const double begin = sim.t_us;
    const double end = sim.t_us + 500000;
    while (sim.t_us < end)
    {
        checking = sim.t_us > begin + 10000;
        sim.cv[1]    = float(sim.t_us / 1e6); // a ramp, 1 per second
        sim.gates[2] = std::fmod(sim.t_us, 10000.0) < 3000.0;
        sim.step();
    }
    CHECK(worst_cv < 1e-4);
    // Edges may land one sample apart (stamped and polled per sample).
    CHECK(gate_mismatch < 50 * 2 * 3);
}
