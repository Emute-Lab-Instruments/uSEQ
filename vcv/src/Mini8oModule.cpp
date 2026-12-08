// uSEQ-Mini8o for VCV Rack: an 8 HP expander with 8 bipolar CV outputs,
// copying the uSeqMini8o hardware. Placed next to a uSEQ-VCV module (either
// side, up to 4) it joins that module's expander ring: it runs its own
// engine, takes time and inputs from the main module, and runs the code
// the main module sends for its outputs (a9-a16 for the first, by default).
// See vcv/docs/mini8o-expander-plan.md.

#include "plugin.hpp"
#include "RingFabric.hpp"
#include "Style.hpp"
#include "UseqExpander.hpp"

static const int kFrameRates[]     = {250, 500, 1000, 2000, 4000};
static const int kNumFrameRates    = 5;
static const int kDefaultFrameRate = 2; // 1 kHz

struct Mini8oModule : Module
{
    static constexpr int N = 8;

    enum ParamIds { NUM_PARAMS };
    enum InputIds { NUM_INPUTS };
    enum OutputIds { CV_OUT, NUM_OUTPUTS = CV_OUT + N };
    // Two lights per output (pink: positive, blue: negative), then "linked".
    enum LightIds { OUT_LIGHT, LINK_LIGHT = OUT_LIGHT + 2 * N, NUM_LIGHTS };

    // ── Settings (context menu, saved in the patch) ──────────────────────
    int frameRateIndex = kDefaultFrameRate;
    int voltage        = 0; // 0: -5..+5 V, 1: 0..10 V, 2: -10..+10 V
    bool interpolate   = false;

    // ── Engine and ring ──────────────────────────────────────────────────
    UseqExpander core;
    RingSlot slot;
    std::shared_ptr<RingGeneration> generation; // audio thread
    ring::PipePort port;
    bool hasLink = false;

    int sampleInFrame = 0, samplesPerFrame = 48;
    float cvPrev[N] = {}, cvCur[N] = {};
    dsp::ClockDivider lightDivider;

    Mini8oModule()
    {
        config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
        for (int i = 0; i < N; i++)
            configOutput(CV_OUT + i, string::f("CV out %d", i + 1));
        configLight(LINK_LIGHT, "Linked to a uSEQ module");
        lightDivider.setDivision(64);
        core.startWorker();
    }

    ~Mini8oModule() override { core.stopWorker(); }

    uint32_t uid() const { return uint32_t(id) ? uint32_t(id) : 1u; }

    void process(const ProcessArgs& args) override
    {
        const int64_t frame = APP->engine->getFrame();
        const double nowUs  = double(frame) / args.sampleRate * 1e6;

        // A new place in a ring, from the main module.
        if (slot.changed.load())
        {
            std::unique_lock<std::mutex> lock(slot.mutex, std::try_to_lock);
            if (lock.owns_lock())
            {
                generation = slot.generation;
                const int index = slot.index;
                slot.changed = false;
                lock.unlock();
                if (generation && index > 0 && index < (int)generation->size())
                {
                    port.set(generation->tx(index), generation->rx(index));
                    core.setLink(&port, uid());
                    hasLink = true;
                }
            }
        }
        // No main module has claimed us for a while: we were moved away.
        const int64_t claimed = slot.claimedFrame.load();
        if (hasLink && (claimed < 0 || frame - claimed > (int64_t)(args.sampleRate * 0.25f)))
        {
            core.setLink(nullptr, uid());
            port.set(nullptr, nullptr);
            generation.reset();
            hasLink = false;
        }

        port.setNow(nowUs);
        core.poll(nowUs);

        if (sampleInFrame == 0)
        {
            samplesPerFrame =
                std::max(1, (int)std::lround(args.sampleRate / kFrameRates[frameRateIndex]));
            if (core.tick(nowUs))
            {
                for (int i = 0; i < N; i++)
                {
                    cvPrev[i] = cvCur[i];
                    cvCur[i]  = clamp((float)core.cvOut(i), 0.f, 1.f);
                }
            }
        }
        sampleInFrame++;

        const float frac = interpolate ? (float)sampleInFrame / samplesPerFrame : 1.f;
        for (int i = 0; i < N; i++)
        {
            const float v = cvPrev[i] + (cvCur[i] - cvPrev[i]) * frac;
            outputs[CV_OUT + i].setVoltage(volts(v));
        }
        if (sampleInFrame >= samplesPerFrame)
            sampleInFrame = 0;

        if (lightDivider.process())
        {
            const float dt = args.sampleTime * lightDivider.getDivision();
            const bool clash = core.clash();
            // A clashing expander blinks all its lights.
            const bool blinkOn = std::fmod(nowUs * 1e-6, 0.5) < 0.25;
            for (int i = 0; i < N; i++)
            {
                const float v = cvCur[i];
                float pink, blue;
                if (voltage == 1)
                {
                    pink = v;
                    blue = 0.f;
                }
                else
                {
                    pink = std::max(0.f, v * 2.f - 1.f);
                    blue = std::max(0.f, 1.f - v * 2.f);
                }
                if (clash)
                {
                    pink = blinkOn ? 1.f : 0.f;
                    blue = 0.f;
                }
                lights[OUT_LIGHT + 2 * i].setBrightnessSmooth(pink, dt);
                lights[OUT_LIGHT + 2 * i + 1].setBrightnessSmooth(blue, dt);
            }
            lights[LINK_LIGHT].setBrightness(core.linked() ? 1.f : 0.f);
        }
    }

    float volts(float v) const
    {
        switch (voltage)
        {
        case 1: return v * 10.f;
        case 2: return v * 20.f - 10.f;
        default: return v * 10.f - 5.f;
        }
    }

    // Output label: a9 ... a16 for an expander starting at a9.
    std::string outputLabel(int i) const
    {
        const int first = core.first();
        return first ? string::f("a%d", first + i) : std::string("--");
    }

    // ── Persistence ──────────────────────────────────────────────────────

    json_t* dataToJson() override
    {
        json_t* root = json_object();
        json_object_set_new(root, "range", json_integer(core.first()));
        json_object_set_new(root, "frameRate", json_integer(kFrameRates[frameRateIndex]));
        json_object_set_new(root, "voltage", json_integer(voltage));
        json_object_set_new(root, "interpolate", json_boolean(interpolate));
        json_t* code = json_array();
        for (const std::string& form : core.saveState())
            json_array_append_new(code, json_string(form.c_str()));
        json_object_set_new(root, "code", code);
        return root;
    }

    void dataFromJson(json_t* root) override
    {
        if (json_t* v = json_object_get(root, "range"))
            core.restoreFirst(clamp((int)json_integer_value(v), 0, 255));
        if (json_t* v = json_object_get(root, "voltage"))
            voltage = clamp((int)json_integer_value(v), 0, 2);
        if (json_t* v = json_object_get(root, "interpolate"))
            interpolate = json_boolean_value(v);
        if (json_t* v = json_object_get(root, "frameRate"))
            for (int i = 0; i < kNumFrameRates; i++)
                if (kFrameRates[i] == (int)json_integer_value(v))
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
            const int failed = core.loadState(forms);
            if (failed > 0)
                WARN("uSEQ-Mini8o: %d of %d saved forms failed to load", failed,
                     (int)forms.size());
        }
    }
};

RingSlot* mini8oSlot(Module* m)
{
    return m && m->model == modelMini8o ? &static_cast<Mini8oModule*>(m)->slot : nullptr;
}

// ── Widgets ────────────────────────────────────────────────────────────────

namespace mini8o_layout
{
const int kHp         = 8;
const float kColX[2]  = {11.4f, 29.2f}; // mm, two columns of four
const float kFirstY   = 50.0f;
const float kRowPitch = 16.5f;
const float kRingR    = 4.6f;
} // namespace mini8o_layout

static Vec mini8oJackMm(int i)
{
    using namespace mini8o_layout;
    return Vec(kColX[i / 4], kFirstY + kRowPitch * (i % 4));
}

struct Mini8oPanel : Widget
{
    Mini8oModule* module = nullptr;
    std::shared_ptr<window::Svg> logo;

    Mini8oPanel() { logo = window::Svg::load(asset::plugin(pluginInstance, "res/emute_logo.svg")); }

    void draw(const DrawArgs& args) override
    {
        NVGcontext* vg = args.vg;
        drawEmutePanel(vg, box.size, logo, "MINI8O");
        for (int i = 0; i < Mini8oModule::N; i++)
            drawOutputRing(vg, mm2px(mini8oJackMm(i)), mini8o_layout::kRingR);

        std::shared_ptr<window::Font> font = anybodyMedium();
        if (!font)
            return Widget::draw(args);
        nvgFontFaceId(vg, font->handle);
        nvgFillColor(vg, colours::kPink);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

        // Status: range, or why there isn't one.
        nvgFontSize(vg, 8.f);
        std::string status = "a9-a16";
        if (module)
        {
            const int first = module->core.first();
            if (!module->core.linked())
                status = "not linked";
            else if (module->core.clash())
                status = "range clash";
            else if (first)
                status = string::f("a%d-a%d", first, first + 7);
            else
                status = "no range";
        }
        nvgText(vg, box.size.x / 2, mm2px(30.f), status.c_str(), nullptr);

        // Output names above the jacks.
        nvgFontSize(vg, 7.f);
        for (int i = 0; i < Mini8oModule::N; i++)
        {
            const std::string label = module ? module->outputLabel(i) : string::f("a%d", 9 + i);
            const Vec p = mm2px(mini8oJackMm(i).plus(Vec(0, -7.0f)));
            nvgText(vg, p.x, p.y, label.c_str(), nullptr);
        }
        Widget::draw(args);
    }
};

struct Mini8oWidget : ModuleWidget
{
    Mini8oWidget(Mini8oModule* module)
    {
        setModule(module);
        box.size = Vec(mini8o_layout::kHp * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        Mini8oPanel* panel = new Mini8oPanel;
        panel->box.size = box.size;
        panel->module   = module;
        setPanel(panel);

        for (int i = 0; i < Mini8oModule::N; i++)
        {
            const Vec jack = mini8oJackMm(i);
            addOutput(createOutputCentered<PJ301MPort>(mm2px(jack), module,
                                                       Mini8oModule::CV_OUT + i));
            addChild(createLightCentered<SmallLight<TPinkBlueLight<>>>(
                mm2px(jack.plus(Vec(5.6f, -4.3f))), module, Mini8oModule::OUT_LIGHT + 2 * i));
        }
        addChild(createLightCentered<SmallLight<TPinkLight<>>>(
            mm2px(Vec(px2mm(box.size.x) / 2, 24.5f)), module, Mini8oModule::LINK_LIGHT));

        addChild(createWidget<ScrewBlack>(Vec(RACK_GRID_WIDTH, 0)));
        addChild(createWidget<ScrewBlack>(Vec(box.size.x - 2 * RACK_GRID_WIDTH, 0)));
        addChild(createWidget<ScrewBlack>(Vec(RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
        addChild(createWidget<ScrewBlack>(
            Vec(box.size.x - 2 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
    }

    void appendContextMenu(Menu* menu) override
    {
        Mini8oModule* m = getModule<Mini8oModule>();
        if (!m)
            return;
        menu->addChild(new MenuSeparator);
        const int first = m->core.first();
        menu->addChild(createMenuLabel(
            m->core.linked()
                ? string::f("Ring position %d, outputs %s", m->core.position(),
                            first ? string::f("a%d-a%d", first, first + 7).c_str() : "unset")
                : std::string("Not linked: place next to a uSEQ-VCV module")));
        menu->addChild(createMenuLabel("Set outputs from code: (expander-range position first)"));

        std::vector<std::string> rates;
        for (int i = 0; i < kNumFrameRates; i++)
            rates.push_back(string::f("%d Hz", kFrameRates[i]));
        menu->addChild(createIndexPtrSubmenuItem("Frame rate", rates, &m->frameRateIndex));
        menu->addChild(createIndexPtrSubmenuItem(
            "CV output range", {"-5 V to +5 V", "0 V to 10 V", "-10 V to +10 V"}, &m->voltage));
        menu->addChild(
            createBoolPtrMenuItem("Interpolate CV between frames", "", &m->interpolate));
    }
};

Model* modelMini8o = createModel<Mini8oModule, Mini8oWidget>("uSEQMini8o");
