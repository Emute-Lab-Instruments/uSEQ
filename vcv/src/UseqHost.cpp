#include "UseqHost.hpp"

#include "firmware/hardware_io.h"
#include "firmware/serial_protocol.h"
#include "ring/ring_node.h"
#include "ring/ring_router.h"
#include "signal_engine/signal_engine.h"

#include <cstdio>
#include <cstring>

namespace
{

constexpr size_t kOutboundCap = 256 * 1024;
constexpr size_t kMaxEdges    = 64;
constexpr double kReplyTimeoutUs = 250000.0;
constexpr double kMinApplyDelayUs = 3000.0;

// hw input slot for each gate jack (see UseqEngine.hpp)
int gateSlot(int i) { return i < 2 ? i : 16 + (i - 2); }

const char* const kGateIds[UseqHost::kMaxGateIn] = {"in1", "in2", "in3", "in4",
                                                    "in5", "in6", "in7", "in8"};

} // namespace

struct UseqHost::Impl
{
    firmware::SerialProtocol serial;
    std::string outbound;
    char codeBuffer[2048] = {};

    // Raw jack values (audio thread).
    float cv[UseqHost::kMaxCvIn]      = {};
    bool gates[UseqHost::kMaxGateIn]  = {};

    // Gate edges for the editor (audio thread writes under the engine lock,
    // network thread reads under it).
    struct Edge
    {
        uint8_t gate;
        bool high;
        uint32_t ms;
    };
    Edge edges[kMaxEdges] = {};
    size_t edgeCount      = 0;
    bool lastGate[UseqHost::kMaxGateIn] = {};
    bool gatesInitialised = false;

    // ── Ring, audio thread only ──────────────────────────────────────────
    ring::RingNode node;
    ring::ILinkPort* link = nullptr;

    // ── Ring mailboxes (ringMutex; the audio side only try_locks) ────────
    struct OutCode
    {
        uint32_t uid;
        uint16_t request;
        uint32_t applyAt;
        std::string text;
    };
    struct OutAssign
    {
        uint32_t uid;
        uint8_t first;
    };
    std::mutex ringMutex;
    std::deque<OutCode> outCode;
    std::deque<OutAssign> outAssign;
    std::deque<ring::Reply> inReplies;
    std::vector<ring::MapEntry> map;   // snapshot of the node's map
    std::string modulesJson;           // hello "modules", built from map

    // ── Requests waiting for expanders (network thread only) ─────────────
    struct Wait
    {
        uint16_t ringRequest;
        uint32_t uid;
        uint16_t offset;
        bool done;
    };
    struct LocalForm
    {
        uint16_t offset, length;
    };
    struct TaggedDiag
    {
        UseqEngine::Diagnostic d;
        std::string module;
    };
    struct Pending
    {
        std::string requestId;
        std::string code;
        double applyAtUs = 0.0;
        std::vector<LocalForm> local;
        bool localDone = false;
        std::vector<Wait> waits;
        bool ok = true;
        std::string text;
        std::vector<TaggedDiag> diags;
    };
    std::deque<Pending> pending;
    uint16_t nextRingRequest = 1;

    static void write(void* ctx, const uint8_t* bytes, size_t len)
    {
        Impl* self = static_cast<Impl*>(ctx);
        // Reserved up front, so appends on the audio thread don't allocate.
        if (self->outbound.size() + len > kOutboundCap)
            return; // editor not draining: drop, like a full USB TX buffer
        self->outbound.append(reinterpret_cast<const char*>(bytes), len);
    }

    std::string moduleName(uint32_t uid)
    {
        std::lock_guard<std::mutex> lock(ringMutex);
        for (const ring::MapEntry& e : map)
            if (e.uid == uid)
                return "expander-" + std::to_string(e.position);
        return "expander";
    }

    void respond(Pending& p);
};

UseqHost::UseqHost() : impl(new Impl)
{
    impl->outbound.reserve(kOutboundCap);
    firmware::SerialProtocol& s = impl->serial;
    s.engine            = &eng.raw();
    s.num_serial_outs   = 9; // time + s1-s8, as on hardware
    s.num_serial_ins    = 2; // ain1, ain2 streamed to the editor
    s.init();
    s.host_write        = &Impl::write;
    s.host_write_ctx    = impl.get();
    s.host_modules_json = &UseqHost::modulesJson;
    impl->node.init(ring::Role::Main, 1);
}

UseqHost::~UseqHost() = default;

// ── Network side ─────────────────────────────────────────────────────────

const char* UseqHost::modulesJson(void* ctx)
{
    Impl* h = static_cast<Impl*>(ctx);
    std::lock_guard<std::mutex> lock(h->ringMutex);
    std::string j = "[";
    for (size_t i = 0; i < h->map.size(); i++)
    {
        const ring::MapEntry& e = h->map[i];
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "%s{\"kind\":\"ring-expander\",\"product\":\"uSEQ-Mini8o\","
                      "\"connectedVia\":\"ring\",\"position\":%d,\"range\":\"a%d-a%d\","
                      "\"clash\":%s,\"uid\":%u}",
                      i ? "," : "", e.position, e.first, e.first + e.count - 1,
                      e.clash ? "true" : "false", e.uid);
        j += buf;
    }
    h->modulesJson = j + "]";
    return h->modulesJson.c_str();
}

void UseqHost::receive(const uint8_t* bytes, size_t len)
{
    Impl& h = *impl;
    size_t offset = 0;
    // The protocol's ring holds 2 KB; feed it in pieces, draining complete
    // requests between pieces, so a large burst is not truncated.
    do
    {
        {
            std::lock_guard<std::mutex> lock(eng.mutex());
            offset += h.serial.rx_inject(bytes + offset, len - offset);
        }
        for (;;)
        {
            size_t n = 0;
            {
                std::lock_guard<std::mutex> compileLock(UseqEngine::compileMutex());
                std::lock_guard<std::mutex> lock(eng.mutex());
                if (!h.serial.has_incoming())
                    break;
                if (!h.serial.read_command(h.codeBuffer, sizeof(h.codeBuffer)))
                    continue; // hello, ping, stream-config, ... handled inside
                n = strnlen(h.codeBuffer, sizeof(h.codeBuffer));
            }
            handleEval(h.codeBuffer, n);
        }
    } while (offset < len);
}

void UseqHost::handleEval(const char* code, size_t n)
{
    Impl& h = *impl;

    // Snapshot of the ring.
    std::vector<ring::MapEntry> map;
    {
        std::lock_guard<std::mutex> lock(h.ringMutex);
        map = h.map;
    }

    ring::RoutedForm forms[64];
    size_t count = 0;
    bool needsRing = false;
    if (!map.empty())
    {
        count = ring::route(code, n, map.data(), (int)map.size(), forms, 64);
        for (size_t i = 0; i < count; i++)
            if (forms[i].where != ring::Destination::Main)
                needsRing = true;
    }

    std::lock_guard<std::mutex> compileLock(UseqEngine::compileMutex());
    std::lock_guard<std::mutex> lock(eng.mutex());

    if (!needsRing)
    {
        // No expanders involved: evaluate at once, as on hardware.
        sig::EvalResult result;
        if (n == 13 && std::memcmp(code, "(memory-save)", 13) == 0)
        {
            // The program is written into the patch whenever Rack saves it
            // (including autosave), so there is nothing to do.
            static const char msg[] = "memory saved with the VCV Rack patch";
            result.kind        = sig::EvalResult::Ok;
            result.text        = msg;
            result.text_length = sizeof(msg) - 1;
        }
        else
        {
            result = sig::eval_cold(code, static_cast<uint32_t>(n), eng.raw());
        }
        h.serial.send_eval_response(result);
        eng.captureFailureMode();
        return;
    }

    Impl::Pending p;
    p.requestId = h.serial.request_id();
    p.code.assign(code, n);

    // Routing errors stop the whole request, like a compile error.
    for (size_t i = 0; i < count; i++)
    {
        if (forms[i].where != ring::Destination::Error)
            continue;
        UseqEngine::Diagnostic d;
        d.severity   = static_cast<uint8_t>(sig::DiagnosticSeverity::Error);
        d.category   = static_cast<uint8_t>(sig::DiagnosticCategory::UndefinedName);
        d.start      = forms[i].offset;
        d.length     = forms[i].length;
        d.message    = forms[i].message;
        d.suggestion = forms[i].suggestion ? forms[i].suggestion : "";
        p.diags.push_back({d, "main"});
        p.ok = false;
    }
    if (!p.ok)
    {
        h.respond(p);
        return;
    }

    // Everything in this request is applied at one ring time, far enough
    // ahead for the code to reach every expander.
    size_t ringBytes = 0;
    for (size_t i = 0; i < count; i++)
        if (forms[i].where == ring::Destination::Expander ||
            forms[i].where == ring::Destination::Everyone)
            ringBytes += forms[i].length + 20 * (forms[i].length / 96 + 1);
    const double delayUs = kMinApplyDelayUs + double(ringBytes) * 10.0 * 1.5; // 1 Mbaud
    p.applyAtUs = ringNow.load() + delayUs;
    const uint32_t applyWire = ring::wire_time(p.applyAtUs);

    std::vector<Impl::OutCode> outCode;
    std::vector<Impl::OutAssign> outAssign;
    for (size_t i = 0; i < count; i++)
    {
        const ring::RoutedForm& f = forms[i];
        switch (f.where)
        {
        case ring::Destination::Main:
            p.local.push_back({f.offset, f.length});
            break;
        case ring::Destination::Everyone:
        case ring::Destination::Expander:
        {
            const uint16_t req = h.nextRingRequest++;
            if (h.nextRingRequest == 0)
                h.nextRingRequest = 1;
            outCode.push_back({f.where == ring::Destination::Everyone ? 0u : f.uid, req,
                               applyWire, std::string(code + f.offset, f.length)});
            if (f.where == ring::Destination::Everyone)
            {
                p.local.push_back({f.offset, f.length});
                for (const ring::MapEntry& e : map)
                    if (!e.clash)
                        p.waits.push_back({req, e.uid, f.offset, false});
            }
            else
                p.waits.push_back({req, f.uid, f.offset, false});
            break;
        }
        case ring::Destination::Command:
        {
            // (expanders) / (expander-range position first)
            const std::string form(code + f.offset, f.length);
            int pos = 0, first = 0;
            if (std::sscanf(form.c_str(), " ( expander-range %d %d", &pos, &first) == 2)
            {
                const ring::MapEntry* target = nullptr;
                for (const ring::MapEntry& e : map)
                    if (e.position == pos)
                        target = &e;
                const char* err = nullptr;
                if (!target)
                    err = "There is no expander at that position";
                else if (first < 9 || first + target->count - 1 > 255)
                    err = "Expander outputs start at a9 or above";
                else
                {
                    for (const ring::MapEntry& e : map)
                        if (&e != target && e.first && first < e.first + e.count &&
                            e.first < first + target->count)
                            err = "Those outputs belong to another expander";
                }
                if (err)
                {
                    UseqEngine::Diagnostic d;
                    d.category   = static_cast<uint8_t>(sig::DiagnosticCategory::Boundary);
                    d.start      = f.offset;
                    d.length     = f.length;
                    d.message    = err;
                    d.suggestion = "Try: (expanders) to see the ranges";
                    p.diags.push_back({d, "main"});
                    p.ok = false;
                }
                else
                {
                    outAssign.push_back({target->uid, uint8_t(first)});
                    p.text = "expander " + std::to_string(pos) + ": a" + std::to_string(first) +
                             "-a" + std::to_string(first + target->count - 1);
                }
            }
            else
            {
                std::string t;
                for (const ring::MapEntry& e : map)
                    t += (t.empty() ? "" : "\n") + std::to_string(e.position) +
                         ": uSEQ-Mini8o a" + std::to_string(e.first) + "-a" +
                         std::to_string(e.first + e.count - 1) + (e.clash ? " (clash)" : "");
                p.text = t.empty() ? "no expanders" : t;
            }
            break;
        }
        case ring::Destination::Error:
            break;
        }
    }

    if (!outCode.empty() || !outAssign.empty())
    {
        std::lock_guard<std::mutex> rl(h.ringMutex);
        for (auto& c : outCode)
            h.outCode.push_back(std::move(c));
        for (auto& a : outAssign)
            h.outAssign.push_back(a);
    }

    if (p.local.empty() && p.waits.empty())
    {
        h.respond(p);
        return;
    }
    h.pending.push_back(std::move(p));
}

void UseqHost::Impl::respond(Pending& p)
{
    sig::EvalResult r;
    r.kind = p.ok ? (p.text.empty() ? sig::EvalResult::Ok : sig::EvalResult::Text)
                  : sig::EvalResult::Error;
    r.text        = p.text.empty() ? nullptr : p.text.c_str();
    r.text_length = static_cast<uint16_t>(p.text.size());
    const char* modules[8] = {};
    for (size_t i = 0; i < p.diags.size() && i < 8; i++)
    {
        const UseqEngine::Diagnostic& d = p.diags[i].d;
        sig::Diagnostic& o = r.diagnostics[i];
        o.severity   = static_cast<sig::DiagnosticSeverity>(d.severity);
        o.category   = static_cast<sig::DiagnosticCategory>(d.category);
        o.span_start = d.start;
        o.span_len   = d.length;
        o.message    = d.message.c_str();
        o.suggestion = d.suggestion.empty() ? nullptr : d.suggestion.c_str();
        modules[i]   = p.diags[i].module.c_str();
        r.diagnostic_count = uint8_t(i + 1);
    }
    serial.send_eval_response(r, p.requestId.c_str(), modules);
}

void UseqHost::pumpEvents()
{
    Impl& h = *impl;

    // Gate edges for the editor's hardware bindings.
    {
        std::lock_guard<std::mutex> lock(eng.mutex());
        for (size_t i = 0; i < h.edgeCount; i++)
        {
            const Impl::Edge& e = h.edges[i];
            h.serial.send_hw_input("gate", kGateIds[e.gate], e.high ? "pressed" : "released",
                                   e.ms);
        }
        h.edgeCount = 0;
    }

    // Replies from expanders (dropped if nothing waits for them).
    std::deque<ring::Reply> replies;
    {
        std::lock_guard<std::mutex> rl(h.ringMutex);
        replies.swap(h.inReplies);
    }
    if (h.pending.empty())
        return;
    for (const ring::Reply& rep : replies)
    {
        for (Impl::Pending& p : h.pending)
        {
            for (Impl::Wait& w : p.waits)
            {
                if (w.done || w.ringRequest != rep.request || w.uid != rep.uid)
                    continue;
                if (rep.kind == ring::Reply::Kind::Diag)
                {
                    UseqEngine::Diagnostic d;
                    d.severity   = rep.severity;
                    d.category   = rep.category;
                    d.start      = uint16_t(rep.start + w.offset);
                    d.length     = rep.length;
                    d.message    = rep.text;
                    d.suggestion = rep.suggestion;
                    p.diags.push_back({d, h.moduleName(rep.uid)});
                }
                else
                {
                    w.done = true;
                    if (!rep.ok)
                        p.ok = false;
                    if (rep.text[0] && p.text.empty())
                        p.text = rep.text;
                }
            }
        }
    }

    const double now = ringNow.load();
    while (!h.pending.empty())
    {
        Impl::Pending& p = h.pending.front();

        // This module's share, at the agreed time.
        if (!p.localDone && now >= p.applyAtUs)
        {
            std::lock_guard<std::mutex> compileLock(UseqEngine::compileMutex());
            std::lock_guard<std::mutex> lock(eng.mutex());
            for (const Impl::LocalForm& f : p.local)
            {
                sig::EvalResult r = sig::eval_cold(p.code.data() + f.offset, f.length, eng.raw());
                UseqEngine::Outcome o;
                eng.copyOutcome(r, o);
                if (!o.ok)
                    p.ok = false;
                if (!o.text.empty())
                    p.text = o.text;
                for (UseqEngine::Diagnostic& d : o.diagnostics)
                {
                    d.start = uint16_t(d.start + f.offset);
                    p.diags.push_back({d, "main"});
                }
            }
            eng.captureFailureMode();
            p.localDone = true;
        }

        bool waiting = false;
        for (const Impl::Wait& w : p.waits)
            waiting = waiting || !w.done;
        const bool late = now > p.applyAtUs + kReplyTimeoutUs;
        if (!p.localDone || (waiting && !late))
            break; // requests are answered in order

        if (waiting)
        {
            for (Impl::Wait& w : p.waits)
            {
                if (w.done)
                    continue;
                UseqEngine::Diagnostic d;
                d.category = static_cast<uint8_t>(sig::DiagnosticCategory::Runtime);
                d.start    = w.offset;
                d.message  = h.moduleName(w.uid) + " did not reply";
                d.suggestion = "Check the expander is next to the uSEQ module";
                p.diags.push_back({d, h.moduleName(w.uid)});
                p.ok = false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(eng.mutex());
            h.respond(p);
        }
        h.pending.pop_front();
    }
}

std::string UseqHost::takeOutbound()
{
    std::lock_guard<std::mutex> lock(eng.mutex());
    std::string out(impl->outbound); // copy keeps the reserved buffer
    impl->outbound.clear();
    return out;
}

void UseqHost::resetSession()
{
    std::lock_guard<std::mutex> lock(eng.mutex());
    impl->serial.init(); // back to pre-hello state, default stream channels
    impl->outbound.clear();
    impl->edgeCount = 0;
}

// ── Audio side ───────────────────────────────────────────────────────────

void UseqHost::setGateIn(int index, bool high)
{
    if (index >= 0 && index < kMaxGateIn)
        impl->gates[index] = high;
}

void UseqHost::setCvIn(int index, double value)
{
    if (index >= 0 && index < kMaxCvIn)
        impl->cv[index] = static_cast<float>(value);
}

void UseqHost::setRingLink(ring::ILinkPort* link, uint32_t uid)
{
    Impl& h = *impl;
    if (link == h.link)
        return;
    if (h.node.uid() != uid)
        h.node.init(ring::Role::Main, uid);
    h.link = link;
    h.node.set_link(link);
    if (!link)
        expanders = 0;
}

void UseqHost::ringPoll(double nowUs)
{
    Impl& h = *impl;
    ringNow = nowUs;
    if (!h.link)
        return;

    h.node.poll(nowUs);
    const double wallUs = eng.lastWallTime() * 1e6;
    const bool playing  = eng.lastPlaying();
    double logical      = eng.lastLogicalTime();
    if (playing && wallUs > 0)
        logical += (nowUs - wallUs) * 1e-6;
    h.node.set_time(logical, playing);
    h.node.set_inputs(h.cv, h.gates);

    std::unique_lock<std::mutex> rl(h.ringMutex, std::try_to_lock);
    if (!rl.owns_lock())
        return;
    while (!h.outCode.empty())
    {
        const Impl::OutCode& c = h.outCode.front();
        if (!h.node.send_code(c.uid, c.request, c.text.data(), c.text.size(), c.applyAt))
            break; // send queue full: try again next sample
        h.outCode.pop_front();
    }
    while (!h.outAssign.empty())
    {
        if (!h.node.assign(h.outAssign.front().uid, h.outAssign.front().first))
            break;
        h.outAssign.pop_front();
    }
    ring::Reply rep;
    while (h.inReplies.size() < 256 && h.node.pop_reply(rep))
        h.inReplies.push_back(rep);

    // Keep the network side's copy of the map current.
    const int n = h.node.map_size();
    bool changed = (int)h.map.size() != n;
    for (int i = 0; !changed && i < n; i++)
    {
        const ring::MapEntry& a = h.map[i];
        const ring::MapEntry& b = h.node.map()[i];
        changed = a.uid != b.uid || a.position != b.position || a.first != b.first ||
                  a.clash != b.clash;
    }
    if (changed)
        h.map.assign(h.node.map(), h.node.map() + n);
    expanders = n;
}

void UseqHost::onTick(void* ctx, double logicalTime, double wallTime, const double* outputs,
                      size_t outputCount, const double* inputs, size_t inputCount)
{
    Impl& h = *static_cast<Impl*>(ctx);

    // Gate edges for the editor's hardware bindings (wire-protocol §5.10).
    const uint32_t ms = static_cast<uint32_t>(wallTime * 1000.0);
    for (int i = 0; i < kMaxGateIn; i++)
    {
        const bool level = inputs[gateSlot(i)] > 0.5;
        if (h.gatesInitialised && level != h.lastGate[i] && h.edgeCount < kMaxEdges)
            h.edges[h.edgeCount++] = {static_cast<uint8_t>(i), level, ms};
        h.lastGate[i] = level;
    }
    h.gatesInitialised = true;

    h.serial.m_current_time = logicalTime;
    h.serial.host_time_us   = static_cast<uint64_t>(wallTime * 1e6);
    h.serial.send_stream_data(outputs, outputCount, inputs, inputCount);
}

bool UseqHost::tick(double t)
{
    Impl& h = *impl;
    if (h.link && expanders.load() > 0)
    {
        // Linked: read the inputs as the expanders will, played back with
        // the ring's fixed delay, so every module sees the same values.
        double cv[ring::kSharedCv];
        bool gates[ring::kSharedGates];
        const double q = t * 1e6 - ring::kPlaybackDelayUs;
        h.node.own_inputs().cv_at(q, cv);
        h.node.own_inputs().gates_at(q, gates);
        for (int i = 0; i < kMaxCvIn; i++)
            eng.setCvIn(i, cv[i]);
        for (int i = 0; i < kMaxGateIn; i++)
            eng.setGateIn(i, gates[i]);
    }
    else
    {
        for (int i = 0; i < kMaxCvIn; i++)
            eng.setCvIn(i, h.cv[i]);
        for (int i = 0; i < kMaxGateIn; i++)
            eng.setGateIn(i, h.gates[i]);
    }
    return eng.tick(t, &UseqHost::onTick, impl.get());
}
