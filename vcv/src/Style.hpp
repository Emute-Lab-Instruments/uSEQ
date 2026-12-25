#pragma once
// Panel style shared by the uSEQ-VCV and uSEQ-Mini8o modules: Emute Lab
// Myriad faceplate colours, fonts and lights.

#include "plugin.hpp"

// Inverse of Rack's mm2px().
inline float px2mm(float px) { return px * MM_PER_IN / SVG_DPI; }

namespace colours
{
static const NVGcolor kPanel   = nvgRGB(0x00, 0x00, 0x00);
static const NVGcolor kPink    = nvgRGB(0xf4, 0xa7, 0xb0); // labels, logo mark
static const NVGcolor kBlue    = nvgRGB(0x29, 0xb2, 0xef); // display text (Rack's blue LED)
static const NVGcolor kDimBlue = nvgRGB(0x1d, 0x7d, 0xa8); // display status line
static const NVGcolor kWhite   = nvgRGB(0xff, 0xff, 0xff); // output rings
static const NVGcolor kLedPink = nvgRGB(0xff, 0x2e, 0xa6);
static const NVGcolor kLedBlue = nvgRGB(0x29, 0xb2, 0xef);
} // namespace colours

// Single-colour pink LED (the Mini8o "linked" light).
template <typename TBase = GrayModuleLightWidget>
struct TPinkLight : TBase
{
    TPinkLight() { this->addBaseColor(colours::kLedPink); }
};

// Two-colour LED: pink for positive, blue for negative (bipolar outputs).
template <typename TBase = GrayModuleLightWidget>
struct TPinkBlueLight : TBase
{
    TPinkBlueLight()
    {
        this->addBaseColor(colours::kLedPink);
        this->addBaseColor(colours::kLedBlue);
    }
};

// Fonts: static instances of the variable Anybody font (nanovg can only use
// a variable font's default, Thin, instance).
inline std::shared_ptr<window::Font> anybodyMedium()
{
    return APP->window->loadFont(asset::plugin(pluginInstance, "res/fonts/Anybody-Medium.ttf"));
}
inline std::shared_ptr<window::Font> anybodyLight()
{
    return APP->window->loadFont(asset::plugin(pluginInstance, "res/fonts/Anybody-Light.ttf"));
}

// Panels this narrow (4 HP) have one screw at the top left and one at the
// bottom right, so the logo and name go beside them, not between them.
inline bool isNarrowPanel(Vec size) { return px2mm(size.x) < 30.f; }

inline void drawLogo(NVGcontext* vg, const std::shared_ptr<window::Svg>& logo, float xPx,
                     float yPx, float wPx)
{
    if (!logo || !logo->handle || logo->handle->width <= 0 || wPx <= 0)
        return;
    const float s = wPx / logo->handle->width;
    nvgSave(vg);
    nvgTranslate(vg, xPx, yPx);
    nvgScale(vg, s, s);
    window::svgDraw(vg, logo->handle);
    nvgRestore(vg);
}

// Black background, the Emute Lab logo at the top and the module name
// spaced out at the bottom, both kept clear of the screws.
inline void drawEmutePanel(NVGcontext* vg, Vec size, const std::shared_ptr<window::Svg>& logo,
                           const char* name)
{
    nvgBeginPath(vg);
    nvgRect(vg, 0, 0, size.x, size.y);
    nvgFillColor(vg, colours::kPanel);
    nvgFill(vg);

    const bool narrow = isNarrowPanel(size);
    if (narrow)
    {
        // Below the top-left screw, nearly full width.
        const float w = size.x - mm2px(4.f);
        drawLogo(vg, logo, (size.x - w) / 2, mm2px(6.6f), w);
    }
    else
    {
        // Between the top screws (5-10 mm from each edge).
        const float w = mm2px(std::min(24.f, px2mm(size.x) - 22.f));
        drawLogo(vg, logo, (size.x - w) / 2, mm2px(2.2f), w);
    }

    std::shared_ptr<window::Font> light = anybodyLight();
    if (light)
    {
        nvgFontFaceId(vg, light->handle);
        nvgFillColor(vg, colours::kPink);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFontSize(vg, narrow ? 10.f : 13.f);
        nvgTextLetterSpacing(vg, narrow ? 1.f : 2.f);
        nvgText(vg, size.x / 2, size.y - mm2px(narrow ? 8.4f : 4.9f), name, nullptr);
        nvgTextLetterSpacing(vg, 0.f);
    }
}

// Screws: four, or two (top left, bottom right) on a narrow panel.
inline void addPanelScrews(ModuleWidget* w)
{
    const float right = w->box.size.x - 2 * RACK_GRID_WIDTH;
    const float bottom = RACK_GRID_HEIGHT - RACK_GRID_WIDTH;
    w->addChild(createWidget<ScrewBlack>(Vec(RACK_GRID_WIDTH, 0)));
    w->addChild(createWidget<ScrewBlack>(Vec(right, bottom)));
    if (!isNarrowPanel(w->box.size))
    {
        w->addChild(createWidget<ScrewBlack>(Vec(right, 0)));
        w->addChild(createWidget<ScrewBlack>(Vec(RACK_GRID_WIDTH, bottom)));
    }
}

// Two-colour output LED brightness: pink for the positive part of the output
// voltage, blue for the negative part. `v` is the engine's 0..1 output;
// `bipolar` says whether 0..1 maps to a range centred on 0 V.
inline void bipolarLedLevels(float v, bool bipolar, float& pink, float& blue)
{
    if (bipolar)
    {
        pink = std::max(0.f, v * 2.f - 1.f);
        blue = std::max(0.f, 1.f - v * 2.f);
    }
    else
    {
        pink = v;
        blue = 0.f;
    }
}

inline void drawOutputRing(NVGcontext* vg, Vec centrePx, float radiusMm)
{
    nvgBeginPath(vg);
    nvgCircle(vg, centrePx.x, centrePx.y, mm2px(radiusMm));
    nvgStrokeColor(vg, colours::kWhite);
    nvgStrokeWidth(vg, mm2px(0.35f));
    nvgStroke(vg);
}
