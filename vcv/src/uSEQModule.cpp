// uSEQ for VCV Rack.
//
// The uSEQ signal engine (UseqHost) runs at a fixed frame rate inside
// process(): one engine frame every N samples, N = sampleRate / frameRate,
// with time taken from the sample count, so sequences stay locked to
// Rack's engine. The editor (useq-perform with ?nativeBridge=<port>)
// talks to the engine over a loopback WebSocket using the same JSON
// protocol as USB hardware.
//
// Jacks: 8 gate in (in1-in8), 8 CV in (ain1-ain8), 8 CV out (a1-a8) and
// 8 gate out (d1-d8).
//
// The engine's program (cells, functions, outputs) is saved in the patch as
// ModuLisp forms and re-evaluated when the patch loads.
//
// uSEQ-Mini8o expanders placed next to it (either side, up to 4) form an
// expander ring with it (RingFabric.hpp, vcv/docs/mini8o-expander-plan.md).

#include "plugin.hpp"
#include "RingFabric.hpp"
#include "Style.hpp"
#include "UseqHost.hpp"
#include "WsServer.hpp"

#include <algorithm>
#include <deque>
#include <mutex>

static const int kBasePort   = 17890;
static const int kPortTries  = 16;
static const size_t kMaxLines = 64;

static const int kFrameRates[] = {250, 500, 1000, 2000, 4000};
static const int kNumFrameRates = 5;
static const int kDefaultFrameRate = 2; // 1 kHz

struct USeqModule : Module
{
    static constexpr int N = 8; // per jack type

    enum ParamIds { NUM_PARAMS };
    enum InputIds { GATE_IN, CV_IN = GATE_IN + N, NUM_INPUTS = CV_IN + N };
    enum OutputIds { CV_OUT, GATE_OUT = CV_OUT + N, NUM_OUTPUTS = GATE_OUT + N };
    enum LightIds { CV_LIGHT, GATE_LIGHT = CV_LIGHT + N, NUM_LIGHTS = GATE_LIGHT + N };

    // ── Settings (context menu, saved in the patch) ──────────────────────
    int frameRateIndex = kDefaultFrameRate;
    int cvRange = 0;        // 0: 0..10 V, 1: -5..+5 V
    bool interpolate = false;

    // ── Engine ───────────────────────────────────────────────────────────
    UseqHost host;
    int64_t sampleCount = 0; // samples since the module started: engine clock
    int samplesPerFrame = 1;
    int sampleInFrame = 0;  // position within the current frame

    // ── Expander ring ────────────────────────────────────────────────────
    std::shared_ptr<RingGeneration> ringGen;
    std::vector<Module*> ringModules;    // expanders, in ring order
    std::vector<int64_t> ringIds;        // their module ids
    ring::PipePort ringPort;
    dsp::ClockDivider ringCheck;
    bool ringDirty = true;
    float cvPrev[N] = {}, cvCur[N] = {};
    bool gateCur[N] = {};
    dsp::ClockDivider lightDivider;

    // ── Network ──────────────────────────────────────────────────────────
    WsServer server;
    int port = 0;           // port actually bound, 0 if none
    int preferredPort = kBasePort;

    std::mutex linesMutex;
    std::deque<std::string> lines;
    std::string status;

    USeqModule()
    {
        config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
        for (int i = 0; i < N; i++)
        {
            configInput(GATE_IN + i, string::f("Gate in %d (in%d)", i + 1, i + 1));
            configInput(CV_IN + i, string::f("CV in %d (ain%d)", i + 1, i + 1));
            configOutput(CV_OUT + i, string::f("CV out %d (a%d)", i + 1, i + 1));
            configOutput(GATE_OUT + i, string::f("Gate out %d (d%d)", i + 1, i + 1));
        }
        lightDivider.setDivision(64);
        ringCheck.setDivision(256);

        server.setOnOpen([this](int, const std::string& origin) {
            INFO("uSEQ: editor connected%s%s", origin.empty() ? "" : " from ",
                 origin.c_str());
            addLine("-- editor connected");
        });
        server.setOnClose([this](int, const std::string&) {
            addLine("-- editor disconnected");
            if (server.clientCount() == 0)
                host.resetSession();
        });
        server.setOnMessage([this](int, const std::string& payload, bool) {
            logEvals(payload);
            host.receive(reinterpret_cast<const uint8_t*>(payload.data()),
                         payload.size());
        });
        server.setOnIdle([this] {
            host.pumpEvents();
            std::string out = host.takeOutbound();
            if (!out.empty())
                server.broadcastBinary(out);
        });
        startServer();
    }

    ~USeqModule() override { server.stop(); }

    // ── Network ──────────────────────────────────────────────────────────

    void startServer()
    {
        server.stop();
        port = 0;
        // Several modules in one patch each take the next free port.
        for (int p = preferredPort; p < preferredPort + kPortTries; p++)
        {
            if (server.start(p))
            {
                port = p;
                INFO("uSEQ: listening on ws://127.0.0.1:%d", p);
                setStatus(string::f("port %d", p));
                return;
            }
        }
        WARN("uSEQ: no free port in %d-%d", preferredPort, preferredPort + kPortTries - 1);
        setStatus("no free port");
    }

    // Show evaluated code on the panel (display only; the host does the work).
    void logEvals(const std::string& payload)
    {
        size_t start = 0;
        while (start < payload.size())
        {
            size_t nl = payload.find('\n', start);
            size_t end = nl == std::string::npos ? payload.size() : nl;
            if (end > start && payload[start] == '{')
            {
                std::string line = payload.substr(start, end - start);
                json_error_t err;
                if (json_t* req = json_loads(line.c_str(), 0, &err))
                {
                    const char* type = json_string_value(json_object_get(req, "type"));
                    const char* code = json_string_value(json_object_get(req, "code"));
                    if (type && code && std::string(type) == "eval")
                        addLine(std::string("> ") + code);
                    json_decref(req);
                }
            }
            if (nl == std::string::npos)
                break;
            start = nl + 1;
        }
    }

    void addLine(const std::string& s)
    {
        std::lock_guard<std::mutex> lock(linesMutex);
        lines.push_back(s);
        while (lines.size() > kMaxLines)
            lines.pop_front();
    }

    void setStatus(const std::string& s)
    {
        std::lock_guard<std::mutex> lock(linesMutex);
        status = s;
    }

    void snapshot(std::vector<std::string>& outLines, std::string& outStatus)
    {
        std::lock_guard<std::mutex> lock(linesMutex);
        outLines.assign(lines.begin(), lines.end());
        outStatus = status;
        if (server.clientCount() > 0)
            outStatus += " \xc2\xb7 connected";
        if (int n = host.expanderCount())
            outStatus += string::f(" \xc2\xb7 %d exp", n);
    }

    // ── Audio ────────────────────────────────────────────────────────────

    void onSampleRateChange(const SampleRateChangeEvent& e) override
    {
        samplesPerFrame = std::max(
            1, (int)std::lround(e.sampleRate / kFrameRates[frameRateIndex]));
    }

    void onExpanderChange(const ExpanderChangeEvent& e) override
    {
        ringDirty = true;
        Module::onExpanderChange(e);
    }

    // Find the Mini8o modules touching this one and (re)build the ring if
    // they changed. Also renews this module's claim on each of them.
    void updateRing(int64_t frame)
    {
        std::vector<Module*> right, left;
        Module* m = rightExpander.module;
        while (m && mini8oSlot(m) && right.size() < 4)
        {
            right.push_back(m);
            m = m->rightExpander.module;
        }
        m = leftExpander.module;
        while (m && mini8oSlot(m))
        {
            left.push_back(m);
            m = m->leftExpander.module;
        }
        // Expanders between this module and another uSEQ on the left belong
        // to that one.
        if (m && m->model == modelUSeq)
            left.clear();

        std::vector<Module*> order = right;
        for (auto it = left.rbegin(); it != left.rend() && order.size() < 4; ++it)
            order.push_back(*it);
        std::vector<int64_t> ids;
        for (Module* e : order)
            ids.push_back(e->id);

        if (ids != ringIds || !ringGen)
        {
            ringIds     = ids;
            ringModules = order;
            if (order.empty())
            {
                host.setRingLink(nullptr, (uint32_t)id);
                ringGen.reset();
            }
            else
            {
                ringGen = std::make_shared<RingGeneration>(order.size() + 1);
                ringPort.set(ringGen->tx(0), ringGen->rx(0));
                host.setRingLink(nullptr, (uint32_t)id);
                host.setRingLink(&ringPort, (uint32_t)id);
                for (size_t i = 0; i < order.size(); i++)
                {
                    RingSlot* slot = mini8oSlot(order[i]);
                    std::lock_guard<std::mutex> lock(slot->mutex);
                    slot->generation = ringGen;
                    slot->index      = (int)i + 1;
                    slot->changed    = true;
                }
            }
        }
        for (Module* e : ringModules)
            mini8oSlot(e)->claimedFrame = frame;
    }

    void process(const ProcessArgs& args) override
    {
        const int64_t frame = APP->engine->getFrame();
        if (ringCheck.process() || ringDirty)
        {
            ringDirty = false;
            updateRing(frame);
        }

        // Jacks every sample: shared round the ring at its own rate.
        for (int i = 0; i < N; i++)
        {
            host.setGateIn(i, inputs[GATE_IN + i].getVoltage() >= 1.f);
            host.setCvIn(i, inputs[CV_IN + i].getVoltage() / 10.0);
        }
        if (ringGen)
        {
            // Pipes run on Rack's frame clock, shared by every module.
            ringPort.setNow(double(frame) / args.sampleRate * 1e6);
            host.ringPoll(double(sampleCount) / args.sampleRate * 1e6);
        }

        if (sampleInFrame == 0)
            runFrame(args.sampleRate);
        sampleInFrame++;
        sampleCount++;

        // Outputs every sample: CV held or interpolated across the frame.
        const float frac = interpolate ? (float)sampleInFrame / samplesPerFrame : 1.f;
        for (int i = 0; i < N; i++)
        {
            float v = cvPrev[i] + (cvCur[i] - cvPrev[i]) * frac;
            outputs[CV_OUT + i].setVoltage(cvRange == 0 ? v * 10.f : v * 10.f - 5.f);
        }
        for (int i = 0; i < N; i++)
            outputs[GATE_OUT + i].setVoltage(gateCur[i] ? 10.f : 0.f);

        if (sampleInFrame >= samplesPerFrame)
            sampleInFrame = 0;

        if (lightDivider.process())
        {
            const float dt = args.sampleTime * lightDivider.getDivision();
            for (int i = 0; i < N; i++)
            {
                lights[CV_LIGHT + i].setBrightnessSmooth(cvCur[i], dt);
                lights[GATE_LIGHT + i].setBrightnessSmooth(gateCur[i] ? 1.f : 0.f, dt);
            }
        }
    }

    void runFrame(float sampleRate)
    {
        // Time from the sample count, so sequences stay locked to Rack.
        const double timeSec = (double)sampleCount / sampleRate;
        samplesPerFrame =
            std::max(1, (int)std::lround(sampleRate / kFrameRates[frameRateIndex]));

        if (!host.tick(timeSec))
            return; // engine busy compiling: hold this frame's outputs

        for (int i = 0; i < N; i++)
        {
            cvPrev[i] = cvCur[i];
            // Clamp like the hardware DAC: 0..1 spans the output range.
            cvCur[i] = clamp((float)host.cvOut(i), 0.f, 1.f);
            gateCur[i] = host.gateOut(i);
        }
    }

    // ── Persistence ──────────────────────────────────────────────────────

    json_t* dataToJson() override
    {
        json_t* root = json_object();
        json_object_set_new(root, "port", json_integer(preferredPort));
        json_object_set_new(root, "frameRate", json_integer(kFrameRates[frameRateIndex]));
        json_object_set_new(root, "cvRange", json_integer(cvRange));
        json_object_set_new(root, "interpolate", json_boolean(interpolate));

        // The live program, one form per entry, so it reads in the .vcv file.
        json_t* code = json_array();
        for (const std::string& form : host.saveState())
            json_array_append_new(code, json_string(form.c_str()));
        json_object_set_new(root, "code", code);
        return root;
    }

    static int readInt(json_t* root, const char* key, int fallback, int lo, int hi)
    {
        json_t* v = json_object_get(root, key);
        return v ? clamp((int)json_integer_value(v), lo, hi) : fallback;
    }

    void dataFromJson(json_t* root) override
    {
        cvRange  = readInt(root, "cvRange", cvRange, 0, 1);
        if (json_t* v = json_object_get(root, "interpolate"))
            interpolate = json_boolean_value(v);
        int rate = readInt(root, "frameRate", kFrameRates[frameRateIndex], 1, 100000);
        for (int i = 0; i < kNumFrameRates; i++)
            if (kFrameRates[i] == rate)
                frameRateIndex = i;
        if (json_t* code = json_object_get(root, "code"))
        {
            std::vector<std::string> forms;
            size_t i;
            json_t* form;
            json_array_foreach(code, i, form)
            {
                if (const char* text = json_string_value(form))
                    forms.push_back(text);
            }
            const int failed = host.loadState(forms);
            if (failed > 0)
                WARN("uSEQ: %d of %d saved forms failed to load", failed, (int)forms.size());
            addLine(failed ? string::f("-- restored code, %d form(s) failed", failed)
                           : string::f("-- restored %d form(s) from the patch",
                                       (int)forms.size()));
        }

        int p = readInt(root, "port", preferredPort, 1024, 65535);
        if (p != preferredPort)
        {
            preferredPort = p;
            startServer();
        }
    }
};

// ── Widgets ────────────────────────────────────────────────────────────────

namespace layout
{
const float kMargin    = 3.0f;   // mm
const float kColPitch  = 12.7f;  // mm between jack columns
const int kHp          = 12;     // 4 columns of 12.7 mm plus margins
const float kTopY      = 10.0f;  // display top
const float kDisplayH  = 24.0f;
const float kHeaderY   = 38.5f;  // column labels
const float kFirstRowY = 45.0f;
const float kRowPitch  = 9.6f;   // leaves a gap between output rings
const float kRingR     = 4.6f;   // white ring marking an output
} // namespace layout

// Column descriptors, left to right.
struct JackColumn
{
    const char* label;
    bool isInput;
    int firstId;
    int lightId; // -1 for none
};

static const JackColumn kColumns[4] = {
    {"GATE IN", true, USeqModule::GATE_IN, -1},
    {"CV IN", true, USeqModule::CV_IN, -1},
    {"CV OUT", false, USeqModule::CV_OUT, USeqModule::CV_LIGHT},
    {"GATE OUT", false, USeqModule::GATE_OUT, USeqModule::GATE_LIGHT},
};

// Panel width and the jack grid, centred in it.
static float panelWidthPx() { return layout::kHp * RACK_GRID_WIDTH; }
static float columnXMm(int c)
{
    const float x0 = (px2mm(panelWidthPx()) - 4 * layout::kColPitch) / 2.f;
    return x0 + layout::kColPitch * (c + 0.5f);
}
static float rowYMm(int i) { return layout::kFirstRowY + layout::kRowPitch * i; }

// Panel drawn in code (it changes width), in the style of the Emute Lab
// Myriad faceplate: black, Anybody type in pink, the logo at the top, the
// module name spaced out at the bottom, white rings marking outputs.
struct USeqPanel : Widget
{
    std::shared_ptr<window::Svg> logo;

    USeqPanel()
    {
        logo = window::Svg::load(asset::plugin(pluginInstance, "res/emute_logo.svg"));
    }

    void draw(const DrawArgs& args) override
    {
        NVGcontext* vg = args.vg;
        drawEmutePanel(vg, box.size, logo, "uSEQ-VCV");

        // Rings around the output jacks.
        for (int c = 0; c < 4; c++)
        {
            if (kColumns[c].isInput)
                continue;
            for (int i = 0; i < USeqModule::N; i++)
                drawOutputRing(vg, mm2px(Vec(columnXMm(c), rowYMm(i))), layout::kRingR);
        }

        std::shared_ptr<window::Font> font = anybodyMedium();
        std::shared_ptr<window::Font> light = anybodyLight();
        if (font && light)
        {
            nvgFontFaceId(vg, font->handle);
            nvgFillColor(vg, colours::kPink);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

            // Column headings.
            nvgFontSize(vg, 6.8f);
            nvgTextLetterSpacing(vg, 0.f);
            for (int c = 0; c < 4; c++)
                nvgText(vg, mm2px(columnXMm(c)), mm2px(layout::kHeaderY), kColumns[c].label,
                        nullptr);

            // Row numbers in the left gutter.
            nvgFontSize(vg, 7.f);
            for (int i = 0; i < USeqModule::N; i++)
            {
                char n[2] = {char('1' + i), 0};
                nvgText(vg, mm2px(columnXMm(0) - layout::kColPitch / 2 - 1.6f),
                        mm2px(rowYMm(i)), n, nullptr);
            }

        }
        Widget::draw(args);
    }
};

// Status line and recently evaluated code.
struct MessageDisplay : LedDisplay
{
    USeqModule* module = nullptr;

    void drawLayer(const DrawArgs& args, int layer) override
    {
        if (layer == 1)
        {
            std::shared_ptr<window::Font> font = APP->window->loadFont(
                asset::system("res/fonts/ShareTechMono-Regular.ttf"));
            if (!font)
                return;

            std::vector<std::string> lines;
            std::string status = "port 17890";
            if (module)
                module->snapshot(lines, status);
            else
                lines = {"> (d1 (sqr beat))", "> (a1 (sin bar))"};

            const float pad = 3.f, lineH = 9.f, charW = 5.05f; // 9 px mono
            size_t maxChars = (size_t)std::max(1.f, (box.size.x - 2 * pad) / charW);

            nvgFontFaceId(args.vg, font->handle);
            nvgFontSize(args.vg, 9.f);
            nvgTextAlign(args.vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
            nvgScissor(args.vg, 0, 0, box.size.x, box.size.y);

            nvgFillColor(args.vg, colours::kDimBlue);
            nvgText(args.vg, pad, pad, status.substr(0, maxChars).c_str(), nullptr);

            std::vector<std::string> rows;
            for (const auto& l : lines)
                for (size_t i = 0; i < l.size(); i += maxChars)
                    rows.push_back(l.substr(i, maxChars));
            size_t fit = (size_t)std::max(0.f, (box.size.y - 2 * pad - lineH - 3) / lineH);
            size_t first = rows.size() > fit ? rows.size() - fit : 0;

            nvgFillColor(args.vg, colours::kBlue);
            float y = pad + lineH + 3;
            for (size_t i = first; i < rows.size(); i++, y += lineH)
                nvgText(args.vg, pad, y, rows[i].c_str(), nullptr);
            nvgResetScissor(args.vg);
        }
        LedDisplay::drawLayer(args, layer);
    }
};

struct USeqWidget : ModuleWidget
{
    USeqWidget(USeqModule* module)
    {
        setModule(module);
        box.size = Vec(panelWidthPx(), RACK_GRID_HEIGHT);

        USeqPanel* panel = new USeqPanel;
        panel->box.size = box.size;
        setPanel(panel);

        MessageDisplay* display =
            createWidget<MessageDisplay>(mm2px(Vec(layout::kMargin, layout::kTopY)));
        display->box.size =
            mm2px(Vec(px2mm(box.size.x) - 2 * layout::kMargin, layout::kDisplayH));
        display->module = module;
        addChild(display);

        for (int c = 0; c < 4; c++)
        {
            const JackColumn& col = kColumns[c];
            for (int i = 0; i < USeqModule::N; i++)
            {
                const float x = columnXMm(c), y = rowYMm(i);
                const Vec pos = mm2px(Vec(x, y));
                if (col.isInput)
                    addInput(createInputCentered<PJ301MPort>(pos, module, col.firstId + i));
                else
                    addOutput(createOutputCentered<PJ301MPort>(pos, module, col.firstId + i));

                const Vec lightPos = mm2px(Vec(x + 5.0f, y - 4.3f));
                if (col.lightId == USeqModule::CV_LIGHT)
                    addChild(createLightCentered<SmallLight<TPinkLight<>>>(
                        lightPos, module, col.lightId + i));
                else if (col.lightId == USeqModule::GATE_LIGHT)
                    addChild(createLightCentered<SmallLight<BlueLight>>(
                        lightPos, module, col.lightId + i));
            }
        }

        addChild(createWidget<ScrewBlack>(Vec(RACK_GRID_WIDTH, 0)));
        addChild(createWidget<ScrewBlack>(Vec(box.size.x - 2 * RACK_GRID_WIDTH, 0)));
        addChild(createWidget<ScrewBlack>(Vec(RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
        addChild(createWidget<ScrewBlack>(
            Vec(box.size.x - 2 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
    }

    void appendContextMenu(Menu* menu) override
    {
        USeqModule* m = getModule<USeqModule>();
        if (!m)
            return;

        menu->addChild(new MenuSeparator);
        menu->addChild(createMenuLabel(
            m->port ? string::f("Editor: open with ?nativeBridge=%d", m->port)
                    : std::string("Editor: no free port")));


        std::vector<std::string> rates;
        for (int i = 0; i < kNumFrameRates; i++)
            rates.push_back(string::f("%d Hz", kFrameRates[i]));
        menu->addChild(createIndexPtrSubmenuItem("Frame rate", rates, &m->frameRateIndex));
        menu->addChild(createIndexPtrSubmenuItem("CV output range",
                                                 {"0 V to 10 V", "-5 V to +5 V"}, &m->cvRange));
        menu->addChild(createBoolPtrMenuItem("Interpolate CV between frames", "",
                                             &m->interpolate));
    }
};

Model* modelUSeq = createModel<USeqModule, USeqWidget>("uSEQ");
