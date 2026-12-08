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

// Myriad-style LEDs: pink for CV outputs, blue for gate outputs.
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

// Black background, the Emute Lab logo centred between the top screws, and
// the module name spaced out at the bottom.
inline void drawEmutePanel(NVGcontext* vg, Vec size, const std::shared_ptr<window::Svg>& logo,
                           const char* name)
{
    nvgBeginPath(vg);
    nvgRect(vg, 0, 0, size.x, size.y);
    nvgFillColor(vg, colours::kPanel);
    nvgFill(vg);

    if (logo && logo->handle && logo->handle->width > 0)
    {
        // Leave the screws (5-10 mm from each edge) clear.
        const float w = mm2px(std::min(24.f, px2mm(size.x) - 22.f));
        if (w > 0)
        {
            const float s = w / logo->handle->width;
            nvgSave(vg);
            nvgTranslate(vg, (size.x - w) / 2, mm2px(2.2f));
            nvgScale(vg, s, s);
            window::svgDraw(vg, logo->handle);
            nvgRestore(vg);
        }
    }

    std::shared_ptr<window::Font> light = anybodyLight();
    if (light)
    {
        nvgFontFaceId(vg, light->handle);
        nvgFillColor(vg, colours::kPink);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFontSize(vg, 13.f);
        nvgTextLetterSpacing(vg, 2.f);
        nvgText(vg, size.x / 2, size.y - mm2px(4.9f), name, nullptr);
        nvgTextLetterSpacing(vg, 0.f);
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
