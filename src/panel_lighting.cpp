#include "panel_lighting.h"

#include <kemena/ktexture2d.h>

#include <imgui.h>

#include <filesystem>
#include <map>
#include <functional>
#include <cmath>
#include <iomanip>
#include <sstream>

using namespace kemena;
namespace fs = std::filesystem;

namespace
{
    kString lightingPanelFileSize(const fs::path &path)
    {
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (ec)
            return "unknown";
        std::ostringstream ss;
        if (size < 1024)
            ss << size << " B";
        else if (size < 1024 * 1024)
            ss << std::fixed << std::setprecision(1) << (size / 1024.0) << " KB";
        else
            ss << std::fixed << std::setprecision(2) << (size / (1024.0 * 1024.0)) << " MB";
        return ss.str();
    }

    kString lightingPanelByteSize(uint64_t size)
    {
        std::ostringstream ss;
        if (size < 1024)
            ss << size << " B";
        else if (size < 1024 * 1024)
            ss << std::fixed << std::setprecision(1) << (size / 1024.0) << " KB";
        else
            ss << std::fixed << std::setprecision(2) << (size / (1024.0 * 1024.0)) << " MB";
        return ss.str();
    }

}

PanelLighting::PanelLighting(kGuiManager *setGui, Manager *setManager)
    : gui(setGui), manager(setManager)
{
}

void PanelLighting::draw(bool &opened)
{
    if (!opened || !gui || !manager)
        return;

    Manager *m = manager;
    const bool noProject = !m->projectOpened;
    if (noProject)
        gui->beginDisabled(true);

    gui->windowStart("Lighting", &opened);

    if (ImGui::IsWindowAppearing())
    {
        m->ensureLightingSettingsLoaded();
        m->refreshLightingCacheInfo();
    }

    const bool prefabMode = m->hierarchyShowsPrefab;
    const bool worldBusy = m->worldLoading;
    const bool bakeBlocked = worldBusy || prefabMode;

    if (prefabMode)
        ImGui::TextWrapped("Lighting is baked for the main world. Exit prefab editing to generate lighting.");
    if (worldBusy)
        ImGui::TextWrapped("The world is still loading. Baking will be available when it finishes.");

    // ------------------------------------------------------------------
    // Bake settings
    // ------------------------------------------------------------------
    ImGui::TextUnformatted("Bake Settings");
    ImGui::Separator();

    bool settingsChanged = false;
    gui->beginDisabled(bakeBlocked);
    settingsChanged |= ImGui::Checkbox("Bake Lightmaps", &m->lightingSettings.bakeLightmaps);
    settingsChanged |= ImGui::Checkbox("Bake Light Probes", &m->lightingSettings.bakeLightProbes);
    settingsChanged |= ImGui::Checkbox("Bake Reflection Probes", &m->lightingSettings.bakeReflectionProbes);
    gui->endDisabled();

    gui->beginDisabled(bakeBlocked || !m->lightingSettings.bakeLightmaps);
    ImGui::PushItemWidth(140.0f);
    settingsChanged |= ImGui::SliderInt("Lightmap resolution", &m->lightingSettings.lightmapResolution,
                                        32, 1024, "%d px");
    settingsChanged |= ImGui::SliderInt("Lightmap samples", &m->lightingSettings.lightmapSamples,
                                        1, 32, "%d");
    settingsChanged |= ImGui::SliderInt("Light bounces", &m->lightingSettings.lightBounces,
                                        1, 4, "%d");
    ImGui::PopItemWidth();
    gui->endDisabled();

    gui->beginDisabled(bakeBlocked || !m->lightingSettings.bakeLightProbes);
    ImGui::PushItemWidth(140.0f);
    settingsChanged |= ImGui::SliderFloat("Light probe spacing", &m->lightingSettings.lightProbeSpacing,
                                          0.25f, 10.0f, "%.2f m");
    settingsChanged |= ImGui::SliderInt("Light probe samples", &m->lightingSettings.lightProbeSamples,
                                        1, 64, "%d");
    ImGui::PopItemWidth();
    gui->endDisabled();

    gui->beginDisabled(bakeBlocked || !m->lightingSettings.bakeReflectionProbes);
    ImGui::PushItemWidth(140.0f);
    settingsChanged |= ImGui::SliderFloat("Reflection probe spacing", &m->lightingSettings.reflectionProbeSpacing,
                                          0.25f, 20.0f, "%.2f m");
    settingsChanged |= ImGui::SliderInt("Reflection probe samples", &m->lightingSettings.reflectionProbeSamples,
                                        1, 16, "%d");
    settingsChanged |= ImGui::SliderInt("Reflection probe resolution", &m->lightingSettings.reflectionProbeResolution,
                                        8, 128, "%d px");
    ImGui::PopItemWidth();
    gui->endDisabled();

    if (settingsChanged)
        m->saveLightingSettings();

    ImGui::Spacing();
    gui->beginDisabled(bakeBlocked);
    if (ImGui::Button("Generate Lighting", ImVec2(ImGui::GetContentRegionAvail().x, 0.0f)))
        m->generateLighting();
    gui->endDisabled();

    if (!m->lightingStatus.empty())
    {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", m->lightingStatus.c_str());
    }

    // ------------------------------------------------------------------
    // Cache information
    // ------------------------------------------------------------------
    ImGui::Spacing();
    ImGui::TextUnformatted("Lighting Cache");
    ImGui::Separator();
    ImGui::Text("Lightmaps: %d", m->lightingLightmapCount);
    ImGui::Text("Light probes: %d", m->lightingLightProbeCount);
    ImGui::Text("Reflection probes: %d", m->lightingReflectionProbeCount);
    ImGui::Text("Cache size: %s", lightingPanelByteSize(m->lightingCacheBytes).c_str());
    ImGui::TextDisabled("Location: Library/Lighting");
    ImGui::Text("Last bake: %s",
                m->lightingLastBake.empty() ? "never" : m->lightingLastBake.c_str());

    // ------------------------------------------------------------------
    // Probe groups
    // ------------------------------------------------------------------
    ImGui::Spacing();
    ImGui::TextUnformatted("Probe Groups");
    ImGui::Separator();

    kLightProbeGroup *lightGroup = m->getSelectedLightProbeGroup();
    kReflectionProbeGroup *reflectionGroup = m->getSelectedReflectionProbeGroup();
    if (lightGroup)
    {
        ImGui::Text("Selected: %s", lightGroup->getName().c_str());
        ImGui::TextDisabled("Scale the group box over the area to cover.");
        if (ImGui::Button("Add Probe"))
            m->addLightProbeToSelectedGroup();
        ImGui::SameLine();
        if (ImGui::Button("Auto Add Probes"))
            m->autoAddLightProbesToSelectedGroup();
    }
    else if (reflectionGroup)
    {
        ImGui::Text("Selected: %s", reflectionGroup->getName().c_str());
        ImGui::TextDisabled("Scale the group box over the area to cover.");
        if (ImGui::Button("Add Probe"))
            m->addReflectionProbeToSelectedGroup();
        ImGui::SameLine();
        if (ImGui::Button("Auto Add Probes"))
            m->autoAddReflectionProbesToSelectedGroup();
    }
    else
    {
        ImGui::TextDisabled("Select a Light Probe Group or Reflection Probe Group.");
    }

    gui->beginDisabled(worldBusy);
    if (ImGui::Button("New Light Probe Group"))
        m->createLightProbeGroup();
    ImGui::SameLine();
    if (ImGui::Button("New Reflection Probe Group"))
        m->createReflectionProbeGroup();
    gui->endDisabled();

    // ------------------------------------------------------------------
    // Clear actions
    // ------------------------------------------------------------------
    ImGui::Spacing();
    ImGui::TextUnformatted("Clear Baked Data");
    ImGui::Separator();
    gui->beginDisabled(bakeBlocked);
    if (ImGui::Button("Clear Lightmaps"))
        m->clearLightmaps();
    if (ImGui::Button("Clear Light Probes"))
        m->clearLightProbes();
    if (ImGui::Button("Clear Reflection Probes"))
        m->clearReflectionProbes();
    gui->endDisabled();

    // ------------------------------------------------------------------
    // Baked lightmaps
    // ------------------------------------------------------------------
    ImGui::Spacing();
    ImGui::TextUnformatted("Baked Lightmaps");
    ImGui::Separator();
    if (m->lightingLightmapCache.empty())
    {
        ImGui::TextDisabled("No baked lightmaps in the current project.");
    }
    else
    {
        std::map<kString, kMesh *> meshByKey;
        kScene *lightingScene = m->getScene();
        if (lightingScene && lightingScene->getRootNode())
        {
            std::function<void(kObject *)> collectRec = [&](kObject *node)
            {
                if (!node)
                    return;
                if (kMesh *mesh = dynamic_cast<kMesh *>(node))
                    meshByKey[mesh->getLightmapCacheKey()] = mesh;
                for (kObject *child : node->getChildren())
                    collectRec(child);
            };
            collectRec(lightingScene->getRootNode());
        }

        if (ImGui::BeginChild("##LightmapList", ImVec2(0.0f, 160.0f), true))
        {
            for (size_t i = 0; i < m->lightingLightmapCache.size(); ++i)
            {
                const LightingLightmapCacheEntry &entry = m->lightingLightmapCache[i];
                kMesh *mesh = nullptr;
                auto it = meshByKey.find(entry.key);
                if (it != meshByKey.end())
                    mesh = it->second;

                ImGui::PushID((int)i);
                if (mesh && mesh->getLightmapTexture())
                {
                    kTexture2D *tex = mesh->getLightmapTexture();
                    gui->image(tex->getTextureID(), kVec2(64.0f, 64.0f));
                    ImGui::SameLine();
                }
                ImGui::BeginGroup();
                ImGui::TextUnformatted(entry.meshName.empty() ? entry.meshUuid.c_str()
                                                               : entry.meshName.c_str());
                ImGui::TextDisabled("%d x %d  |  scale %.3f  |  %s",
                                    entry.width, entry.height, entry.scale,
                                    lightingPanelFileSize(m->projectPath / entry.file).c_str());
                if (entry.usePrimaryUV)
                    ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.15f, 1.0f),
                                       "UV channel 1 (fallback, no lightmap UVs)");
                ImGui::EndGroup();
                ImGui::PopID();
                if (i + 1 < m->lightingLightmapCache.size())
                    ImGui::Separator();
            }
        }
        ImGui::EndChild();
    }

    gui->windowEnd();

    if (noProject)
        gui->endDisabled();
}
