#include "plugin.hpp"

Plugin* pluginInstance;

void init(Plugin* p)
{
    pluginInstance = p;
    p->addModel(modelUSeq);
    p->addModel(modelMini8o);
}
