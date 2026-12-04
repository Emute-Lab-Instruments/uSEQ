// uSEQ for VCV Rack.
//
// The uSEQ signal engine (UseqHost) runs at a fixed frame rate inside
// process(): one engine frame every N samples, N = sampleRate / frameRate,
// with time taken from the sample count, so sequences stay locked to
// Rack's engine. The editor (useq-perform with ?nativeBridge=<port>)
// talks to the engine over a loopback WebSocket using the same JSON
// protocol as USB hardware.
//
// Jacks: up to 8 gate in (in1-in8), 8 CV in (ain1-ain8), 8 CV out (a1-a8)
// and 8 gate out (d1-d8). How many of each are shown is chosen from the
// context menu; the panel resizes to fit.

#include "plugin.hpp"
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
    int gateIns = 2, cvIns = 2, cvOuts = 3, gateOuts = 3; // uSEQ hardware 1.0
    int frameRateIndex = kDefaultFrameRate;
    int cvRange = 0;        // 0: 0..10 V, 1: -5..+5 V
    bool interpolate = false;

    // ── Engine ───────────────────────────────────────────────────────────
    UseqHost host;
    double timeSec = 0.0;
    int samplesPerFrame = 1;
    int sampleInFrame = 0;  // position within the current frame
    int pendingSamples = 0; // samples since the last engine frame ran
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
    }

    // ── Audio ────────────────────────────────────────────────────────────

    void onSampleRateChange(const SampleRateChangeEvent& e) override
    {
        samplesPerFrame = std::max(
            1, (int)std::lround(e.sampleRate / kFrameRates[frameRateIndex]));
    }

    void process(const ProcessArgs& args) override
    {
        if (sampleInFrame == 0)
            runFrame(args.sampleRate);
        sampleInFrame++;
        pendingSamples++;

        // Outputs every sample: CV held or interpolated across the frame.
        const float frac = interpolate ? (float)sampleInFrame / samplesPerFrame : 1.f;
        for (int i = 0; i < cvOuts; i++)
        {
            float v = cvPrev[i] + (cvCur[i] - cvPrev[i]) * frac;
            outputs[CV_OUT + i].setVoltage(cvRange == 0 ? v * 10.f : v * 10.f - 5.f);
        }
        for (int i = 0; i < gateOuts; i++)
            outputs[GATE_OUT + i].setVoltage(gateCur[i] ? 10.f : 0.f);

        if (sampleInFrame >= samplesPerFrame)
            sampleInFrame = 0;

        if (lightDivider.process())
        {
            const float dt = args.sampleTime * lightDivider.getDivision();
            for (int i = 0; i < N; i++)
            {
                lights[CV_LIGHT + i].setBrightnessSmooth(i < cvOuts ? cvCur[i] : 0.f, dt);
                lights[GATE_LIGHT + i].setBrightnessSmooth(
                    i < gateOuts && gateCur[i] ? 1.f : 0.f, dt);
            }
        }
    }

    void runFrame(float sampleRate)
    {
        // Time advances by the samples since the last frame (0 on the first).
        timeSec += (double)pendingSamples / sampleRate;
        pendingSamples = 0;
        samplesPerFrame =
            std::max(1, (int)std::lround(sampleRate / kFrameRates[frameRateIndex]));

        for (int i = 0; i < N; i++)
        {
            host.setGateIn(i, i < gateIns && inputs[GATE_IN + i].getVoltage() >= 1.f);
            host.setCvIn(i, i < cvIns ? inputs[CV_IN + i].getVoltage() / 10.0 : 0.0);
        }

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
        json_object_set_new(root, "gateIns", json_integer(gateIns));
        json_object_set_new(root, "cvIns", json_integer(cvIns));
        json_object_set_new(root, "cvOuts", json_integer(cvOuts));
        json_object_set_new(root, "gateOuts", json_integer(gateOuts));
        json_object_set_new(root, "frameRate", json_integer(kFrameRates[frameRateIndex]));
        json_object_set_new(root, "cvRange", json_integer(cvRange));
        json_object_set_new(root, "interpolate", json_boolean(interpolate));
        return root;
    }

    static int readInt(json_t* root, const char* key, int fallback, int lo, int hi)
    {
        json_t* v = json_object_get(root, key);
        return v ? clamp((int)json_integer_value(v), lo, hi) : fallback;
    }

    void dataFromJson(json_t* root) override
    {
        gateIns  = readInt(root, "gateIns", gateIns, 0, N);
        cvIns    = readInt(root, "cvIns", cvIns, 0, N);
        cvOuts   = readInt(root, "cvOuts", cvOuts, 0, N);
        gateOuts = readInt(root, "gateOuts", gateOuts, 0, N);
        cvRange  = readInt(root, "cvRange", cvRange, 0, 1);
        if (json_t* v = json_object_get(root, "interpolate"))
            interpolate = json_boolean_value(v);
        int rate = readInt(root, "frameRate", kFrameRates[frameRateIndex], 1, 100000);
        for (int i = 0; i < kNumFrameRates; i++)
            if (kFrameRates[i] == rate)
                frameRateIndex = i;
        int p = readInt(root, "port", preferredPort, 1024, 65535);
        if (p != preferredPort)
        {
            preferredPort = p;
            startServer();
        }
    }
};

// ── Widgets ────────────────────────────────────────────────────────────────

// Inverse of Rack's mm2px().
static float px2mm(float px) { return px * MM_PER_IN / SVG_DPI; }

namespace layout
{
const float kMargin    = 3.0f;   // mm
const float kColPitch  = 12.7f;  // mm between jack columns
const float kMinWidth  = 40.64f; // mm, 8 HP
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
    int USeqModule::*count;
};

static const JackColumn kColumns[4] = {
    {"GATE IN", true, USeqModule::GATE_IN, -1, &USeqModule::gateIns},
    {"CV IN", true, USeqModule::CV_IN, -1, &USeqModule::cvIns},
    {"CV OUT", false, USeqModule::CV_OUT, USeqModule::CV_LIGHT, &USeqModule::cvOuts},
    {"GATE OUT", false, USeqModule::GATE_OUT, USeqModule::GATE_LIGHT, &USeqModule::gateOuts},
};

struct Counts
{
    int c[4] = {2, 2, 3, 3};
    bool operator!=(const Counts& o) const
    {
        return !std::equal(c, c + 4, o.c);
    }
};

static Counts countsOf(USeqModule* m)
{
    Counts k;
    if (m)
        for (int i = 0; i < 4; i++)
            k.c[i] = m->*kColumns[i].count;
    return k;
}

// Emute Lab panel colours (graphics/myriad, Faceplate V5b).
namespace colours
{
static const NVGcolor kPanel = nvgRGB(0x00, 0x00, 0x00);
static const NVGcolor kPink  = nvgRGB(0xf4, 0xa7, 0xb0); // labels, logo mark
static const NVGcolor kWhite = nvgRGB(0xff, 0xff, 0xff); // output rings
} // namespace colours

// Myriad-style LEDs: pink for CV outputs, blue for gate outputs.
template <typename TBase = GrayModuleLightWidget>
struct TPinkLight : TBase
{
    TPinkLight() { this->addBaseColor(nvgRGB(0xff, 0x2e, 0xa6)); }
};

// Panel drawn in code (it changes width), in the style of the Emute Lab
// Myriad faceplate: black, Anybody type in pink, the logo at the top, the
// module name spaced out at the bottom, white rings marking outputs.
struct USeqPanel : Widget
{
    Counts counts;
    float x0Mm = layout::kMargin; // left edge of the first jack column
    std::shared_ptr<window::Svg> logo;

    USeqPanel()
    {
        logo = window::Svg::load(asset::plugin(pluginInstance, "res/emute_logo.svg"));
    }

    void draw(const DrawArgs& args) override
    {
        NVGcontext* vg = args.vg;
        nvgBeginPath(vg);
        nvgRect(vg, 0, 0, box.size.x, box.size.y);
        nvgFillColor(vg, colours::kPanel);
        nvgFill(vg);

        // Logo, centred between the top screws.
        if (logo && logo->handle && logo->handle->width > 0)
        {
            // Leave the screws (5-10 mm from each edge) clear.
            const float w = mm2px(std::min(24.f, px2mm(box.size.x) - 22.f));
            const float s = w / logo->handle->width;
            nvgSave(vg);
            nvgTranslate(vg, (box.size.x - w) / 2, mm2px(2.2f));
            nvgScale(vg, s, s);
            window::svgDraw(vg, logo->handle);
            nvgRestore(vg);
        }

        // Rings around visible output jacks.
        int col = 0;
        for (int c = 0; c < 4; c++)
        {
            if (counts.c[c] == 0)
                continue;
            if (!kColumns[c].isInput)
            {
                const float x = mm2px(x0Mm + layout::kColPitch * (col + 0.5f));
                for (int i = 0; i < counts.c[c]; i++)
                {
                    nvgBeginPath(vg);
                    nvgCircle(vg, x, mm2px(layout::kFirstRowY + layout::kRowPitch * i),
                              mm2px(layout::kRingR));
                    nvgStrokeColor(vg, colours::kWhite);
                    nvgStrokeWidth(vg, mm2px(0.35f));
                    nvgStroke(vg);
                }
            }
            col++;
        }

        // Static instances of the variable Anybody font: nanovg can only
        // use a variable font's default (Thin) instance.
        std::shared_ptr<window::Font> font = APP->window->loadFont(
            asset::plugin(pluginInstance, "res/fonts/Anybody-Medium.ttf"));
        std::shared_ptr<window::Font> light = APP->window->loadFont(
            asset::plugin(pluginInstance, "res/fonts/Anybody-Light.ttf"));
        if (font && light)
        {
            nvgFontFaceId(vg, font->handle);
            nvgFillColor(vg, colours::kPink);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

            // Column headings.
            nvgFontSize(vg, 6.8f);
            nvgTextLetterSpacing(vg, 0.f);
            col = 0;
            int rows = 0;
            for (int c = 0; c < 4; c++)
            {
                if (counts.c[c] == 0)
                    continue;
                const float x = mm2px(x0Mm + layout::kColPitch * (col + 0.5f));
                nvgText(vg, x, mm2px(layout::kHeaderY), kColumns[c].label, nullptr);
                rows = std::max(rows, counts.c[c]);
                col++;
            }

            // Row numbers in the left gutter.
            nvgFontSize(vg, 7.f);
            for (int i = 0; i < rows; i++)
            {
                char n[2] = {char('1' + i), 0};
                nvgText(vg, mm2px(x0Mm - 1.6f),
                        mm2px(layout::kFirstRowY + layout::kRowPitch * i), n, nullptr);
            }

            // Module name, spaced out like MYRIAD.
            nvgFontFaceId(vg, light->handle);
            nvgFontSize(vg, 13.f);
            nvgTextLetterSpacing(vg, 2.f);
            nvgText(vg, box.size.x / 2, box.size.y - mm2px(4.9f), "uSEQ", nullptr);
            nvgTextLetterSpacing(vg, 0.f);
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

            nvgFillColor(args.vg, colours::kWhite);
            nvgText(args.vg, pad, pad, status.substr(0, maxChars).c_str(), nullptr);

            std::vector<std::string> rows;
            for (const auto& l : lines)
                for (size_t i = 0; i < l.size(); i += maxChars)
                    rows.push_back(l.substr(i, maxChars));
            size_t fit = (size_t)std::max(0.f, (box.size.y - 2 * pad - lineH - 3) / lineH);
            size_t first = rows.size() > fit ? rows.size() - fit : 0;

            nvgFillColor(args.vg, colours::kPink);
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
    USeqPanel* panel;
    MessageDisplay* display;
    PortWidget* ports[4][USeqModule::N] = {};
    LightWidget* lights[4][USeqModule::N] = {};
    widget::Widget* screws[4] = {};
    Counts laidOut;
    bool first = true;

    USeqWidget(USeqModule* module)
    {
        setModule(module);
        box.size = Vec(mm2px(layout::kMinWidth), RACK_GRID_HEIGHT);

        panel = new USeqPanel;
        panel->box.size = box.size;
        setPanel(panel);

        display = createWidget<MessageDisplay>(mm2px(Vec(layout::kMargin, layout::kTopY)));
        display->module = module;
        addChild(display);

        for (int c = 0; c < 4; c++)
        {
            const JackColumn& col = kColumns[c];
            for (int i = 0; i < USeqModule::N; i++)
            {
                if (col.isInput)
                    ports[c][i] = createInputCentered<PJ301MPort>(Vec(), module, col.firstId + i);
                else
                    ports[c][i] = createOutputCentered<PJ301MPort>(Vec(), module, col.firstId + i);
                addChild(ports[c][i]);
                if (col.lightId == USeqModule::CV_LIGHT)
                    lights[c][i] = createLightCentered<SmallLight<TPinkLight<>>>(
                        Vec(), module, col.lightId + i);
                else if (col.lightId == USeqModule::GATE_LIGHT)
                    lights[c][i] = createLightCentered<SmallLight<BlueLight>>(
                        Vec(), module, col.lightId + i);
                if (lights[c][i])
                    addChild(lights[c][i]);
            }
        }
        for (int i = 0; i < 4; i++)
        {
            screws[i] = createWidget<ScrewBlack>(Vec());
            addChild(screws[i]);
        }
        relayout(countsOf(module));
    }

    // Position the visible jacks and size the panel for `counts`.
    void relayout(const Counts& counts)
    {
        int cols = 0;
        for (int c = 0; c < 4; c++)
            cols += counts.c[c] > 0;

        float widthMm = std::max(layout::kMinWidth, 2 * layout::kMargin + cols * layout::kColPitch);
        float hp = std::ceil(mm2px(widthMm) / RACK_GRID_WIDTH);
        box.size.x = hp * RACK_GRID_WIDTH;
        panel->box.size = box.size;
        panel->counts = counts;

        // Centre the columns in the panel.
        float colsMm = cols * layout::kColPitch;
        float x0 = (px2mm(box.size.x) - colsMm) / 2.f;

        int col = 0;
        for (int c = 0; c < 4; c++)
        {
            float x = x0 + layout::kColPitch * (col + 0.5f);
            for (int i = 0; i < USeqModule::N; i++)
            {
                PortWidget* p = ports[c][i];
                bool visible = i < counts.c[c];
                if (!visible && p->isVisible() && module)
                    APP->scene->rack->clearCablesOnPort(p); // jack removed
                p->setVisible(visible);
                float y = layout::kFirstRowY + layout::kRowPitch * i;
                p->box.pos = mm2px(Vec(x, y)).minus(p->box.size.div(2));
                if (lights[c][i])
                {
                    lights[c][i]->setVisible(visible);
                    lights[c][i]->box.pos =
                        mm2px(Vec(x + 5.0f, y - 4.3f)).minus(lights[c][i]->box.size.div(2));
                }
            }
            if (counts.c[c] > 0)
                col++;
        }
        panel->x0Mm = x0;

        display->box.size = mm2px(Vec(px2mm(box.size.x) - 2 * layout::kMargin, layout::kDisplayH));

        screws[0]->box.pos = Vec(RACK_GRID_WIDTH, 0);
        screws[1]->box.pos = Vec(box.size.x - 2 * RACK_GRID_WIDTH, 0);
        screws[2]->box.pos = Vec(RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH);
        screws[3]->box.pos =
            Vec(box.size.x - 2 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH);

        laidOut = counts;
    }

    void step() override
    {
        USeqModule* m = getModule<USeqModule>();
        if (m)
        {
            Counts now = countsOf(m);
            if (now != laidOut || first)
            {
                float oldWidth = box.size.x;
                relayout(now);
                // Push neighbours aside if we grew.
                if (box.size.x != oldWidth && APP->scene && APP->scene->rack)
                    APP->scene->rack->setModulePosForce(this, box.pos);
                first = false;
            }
        }
        ModuleWidget::step();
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

        std::vector<std::string> counts;
        for (int i = 0; i <= USeqModule::N; i++)
            counts.push_back(std::to_string(i));
        menu->addChild(createIndexPtrSubmenuItem("Gate inputs", counts, &m->gateIns));
        menu->addChild(createIndexPtrSubmenuItem("CV inputs", counts, &m->cvIns));
        menu->addChild(createIndexPtrSubmenuItem("CV outputs", counts, &m->cvOuts));
        menu->addChild(createIndexPtrSubmenuItem("Gate outputs", counts, &m->gateOuts));

        menu->addChild(new MenuSeparator);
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
