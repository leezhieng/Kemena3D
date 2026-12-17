#pragma once

#include "kemena/kemena.h"
#include "manager.h"

/**
 * @brief Dockable panel for static-lighting bake settings and cache info.
 */
class PanelLighting
{
public:
    PanelLighting(kGuiManager *setGui, Manager *setManager);

    void draw(bool &isOpened);

private:
    kGuiManager *gui = nullptr;
    Manager *manager = nullptr;
};
