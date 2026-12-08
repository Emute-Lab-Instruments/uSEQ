#pragma once
#include <rack.hpp>

using namespace rack;

extern Plugin* pluginInstance;

extern Model* modelUSeq;
extern Model* modelMini8o;

struct RingSlot;
// The ring slot of a uSEQ-Mini8o module, or null for any other module.
RingSlot* mini8oSlot(Module* m);
