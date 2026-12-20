#include "panel_lighting.h"
#include <kemena/lighting_opencl.h>

#include <kemena/ktexture2d.h>

#include <imgui.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <functional>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>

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

    // The Lighting window is usually opened as a floating panel with no saved
    // geometry; give it enough height that all bake controls (including the
    // denoiser selector) are visible without manual scrolling.
    ImGui::SetNextWindowSizeConstraints(ImVec2(340.0f, 460.0f),
                                        ImVec2(4096.0f, 4096.0f));
    ImGui::SetNextWindowSize(ImVec2(380.0f, 560.0f), ImGuiCond_FirstUseEver);
    gui->windowStart("Lighting", &opened);

    if (ImGui::IsWindowAppearing())
    {
        m->ensureLightingSettingsLoaded();
        m->refreshLightingCacheInfo();
    }

    const bool prefabMode = m->hierarchyShowsPrefab;
    const bool worldBusy = m->worldLoading;
    const bool baking = m->isLightingBakeActive();
    const bool bakeBlocked = worldBusy || prefabMode || baking;

    if (prefabMode)
        ImGui::TextWrapped("Lighting is baked for the main world. Exit prefab editing to generate lighting.");
    if (worldBusy)
        ImGui::TextWrapped("The world is still loading. Baking will be available when it finishes.");
    if (baking)
        ImGui::TextWrapped("Baking lighting in the background...");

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

    // Probe OpenCL devices once so the panel can show which runtime will be
    // used and whether the OpenCL-only denoisers are available.
    static bool clProbed = false;
    static bool clHasGpu = false;
    static bool clHasCpu = false;
    static std::string clGpuName;
    static std::string clCpuName;
    if (!clProbed)
    {
        clProbed = true;
        std::string error;
        clHasGpu = lightingcl::probeOpenClDevice(1, clGpuName, error);
        clHasCpu = lightingcl::probeOpenClDevice(0, clCpuName, error);
    }
    const bool clAvailable = clHasGpu || clHasCpu;

    // OpenCL bake device selector: both options run the baker and denoiser on
    // OpenCL, picking a CPU or GPU OpenCL device. Falls back gracefully when
    // the requested device is unavailable.
    {
        gui->beginDisabled(bakeBlocked);
        ImGui::PushItemWidth(140.0f);
        static const char *kDeviceNames[] = {"CPU (OpenCL)", "GPU (OpenCL)"};
        const int current = std::clamp(m->lightingSettings.bakeDevice, 0, 1);
        if (ImGui::BeginCombo("Bake device", kDeviceNames[current]))
        {
            for (int i = 0; i < 2; ++i)
            {
                const bool selected = (i == current);
                if (ImGui::Selectable(kDeviceNames[i], selected))
                {
                    if (m->lightingSettings.bakeDevice != i)
                    {
                        m->lightingSettings.bakeDevice = i;
                        settingsChanged = true;
                    }
                }
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::PopItemWidth();

        if (current == 1)
        {
            if (clHasGpu)
                ImGui::TextDisabled("OpenCL GPU: %s", clGpuName.c_str());
            else if (clHasCpu)
                ImGui::TextDisabled("No OpenCL GPU found; using OpenCL CPU: %s", clCpuName.c_str());
            else
                ImGui::TextDisabled("OpenCL unavailable; using legacy CPU baker.");
        }
        else
        {
            if (clHasCpu)
                ImGui::TextDisabled("OpenCL CPU: %s", clCpuName.c_str());
            else if (clHasGpu)
                ImGui::TextDisabled("No OpenCL CPU device; using OpenCL GPU: %s", clGpuName.c_str());
            else
                ImGui::TextDisabled("OpenCL unavailable; using legacy CPU baker.");
        }
        gui->endDisabled();
    }

    gui->beginDisabled(bakeBlocked || !m->lightingSettings.bakeLightmaps);
    ImGui::PushItemWidth(140.0f);
    {
        static const char *kDenoiserNames[] = {
            "None",
            "Gaussian Blur",
            "Bilateral (edge-aware)",
            "A-Trous Wavelet",
            "Median (firefly)",
            "BM3D (collaborative)",
            "LFBM5D (5D guided)",
            "Non-Local Means"};
        constexpr int kDenoiserCount = (int)(sizeof(kDenoiserNames) / sizeof(kDenoiserNames[0]));
        const int current = std::clamp(m->lightingSettings.lightmapDenoiser, 0, kDenoiserCount - 1);
        if (ImGui::BeginCombo("Indirect denoiser", kDenoiserNames[current]))
        {
            for (int i = 0; i < kDenoiserCount; ++i)
            {
                const bool selected = (i == current);
                if (ImGui::Selectable(kDenoiserNames[i], selected))
                {
                    if (m->lightingSettings.lightmapDenoiser != i)
                    {
                        m->lightingSettings.lightmapDenoiser = i;
                        settingsChanged = true;
                    }
                }
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::TextDisabled(clAvailable
            ? "Denoisers run on the selected OpenCL device."
            : "OpenCL unavailable - CPU denoiser fallback will be used.");
    }
    {
        // Lightmap resolution steps in powers of two (texture-friendly mip sizes).
        static const int kResolutions[] = {32, 64, 128, 256, 512, 1024, 2048, 4096};
        constexpr int kResolutionCount = (int)(sizeof(kResolutions) / sizeof(kResolutions[0]));
        int currentIndex = 0;
        int bestDiff = 1 << 30;
        for (int i = 0; i < kResolutionCount; ++i)
        {
            const int diff = std::abs(m->lightingSettings.lightmapResolution - kResolutions[i]);
            if (diff < bestDiff)
            {
                bestDiff = diff;
                currentIndex = i;
            }
        }
        char preview[32];
        std::snprintf(preview, sizeof(preview), "%d px", kResolutions[currentIndex]);
        if (ImGui::BeginCombo("Lightmap resolution", preview))
        {
            for (int i = 0; i < kResolutionCount; ++i)
            {
                char item[32];
                std::snprintf(item, sizeof(item), "%d px", kResolutions[i]);
                const bool selected = (i == currentIndex);
                if (ImGui::Selectable(item, selected))
                {
                    if (m->lightingSettings.lightmapResolution != kResolutions[i])
                    {
                        m->lightingSettings.lightmapResolution = kResolutions[i];
                        settingsChanged = true;
                    }
                }
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }
    settingsChanged |= ImGui::SliderInt("Lightmap samples", &m->lightingSettings.lightmapSamples,
                                        1, 64, "%d");
    settingsChanged |= ImGui::SliderInt("Light bounces", &m->lightingSettings.lightBounces,
                                        1, 64, "%d");
    ImGui::PopItemWidth();
    gui->endDisabled();

    gui->beginDisabled(bakeBlocked || !m->lightingSettings.bakeLightProbes);
    ImGui::PushItemWidth(140.0f);
    settingsChanged |= ImGui::SliderFloat("Light probe spacing", &m->lightingSettings.lightProbeSpacing,
                                          0.25f, 10.0f, "%.2f m");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Default probe size for newly created Light Probe Groups. "
                          "Each group can override this in the Inspector; Auto Add Probes "
                          "spaces probes by the group's probe size.");
    settingsChanged |= ImGui::SliderInt("Light probe samples", &m->lightingSettings.lightProbeSamples,
                                        1, 64, "%d");
    ImGui::PopItemWidth();
    gui->endDisabled();

    gui->beginDisabled(bakeBlocked || !m->lightingSettings.bakeReflectionProbes);
    ImGui::PushItemWidth(140.0f);
    settingsChanged |= ImGui::SliderFloat("Reflection probe spacing", &m->lightingSettings.reflectionProbeSpacing,
                                          0.25f, 20.0f, "%.2f m");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Default probe size for newly created Reflection Probe Groups. "
                          "Each group can override this in the Inspector; Auto Add Probes "
                          "spaces probes by the group's probe size.");
    {
        // Same power-of-two resolution steps as the lightmap setting.
        static const int kProbeResolutions[] = {32, 64, 128, 256, 512, 1024, 2048, 4096};
        constexpr int kProbeResolutionCount =
            (int)(sizeof(kProbeResolutions) / sizeof(kProbeResolutions[0]));
        int currentIndex = 0;
        int bestDiff = 1 << 30;
        for (int i = 0; i < kProbeResolutionCount; ++i)
        {
            const int diff = std::abs(m->lightingSettings.reflectionProbeResolution -
                                      kProbeResolutions[i]);
            if (diff < bestDiff)
            {
                bestDiff = diff;
                currentIndex = i;
            }
        }
        char preview[32];
        std::snprintf(preview, sizeof(preview), "%d px", kProbeResolutions[currentIndex]);
        if (ImGui::BeginCombo("Reflection probe resolution", preview))
        {
            for (int i = 0; i < kProbeResolutionCount; ++i)
            {
                char item[32];
                std::snprintf(item, sizeof(item), "%d px", kProbeResolutions[i]);
                const bool selected = (i == currentIndex);
                if (ImGui::Selectable(item, selected))
                {
                    if (m->lightingSettings.reflectionProbeResolution != kProbeResolutions[i])
                    {
                        m->lightingSettings.reflectionProbeResolution = kProbeResolutions[i];
                        settingsChanged = true;
                    }
                }
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }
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
        bool showProbes = lightGroup->getProbesVisible();
        if (ImGui::Checkbox("Show Probes##LightProbeGroup", &showProbes))
        {
            lightGroup->setProbesVisible(showProbes);
            m->projectSaved = false;
            m->refreshWindowTitle();
        }
        if (ImGui::Button("Add Probe"))
            m->addLightProbeToSelectedGroup();
        ImGui::SameLine();
        if (ImGui::Button("Auto Add Probes"))
            m->autoAddLightProbesToSelectedGroup();
        ImGui::SameLine();
        if (ImGui::Button("Clear Probes"))
            m->clearLightProbesInSelectedGroup();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Removes every light probe from this group.");
    }
    else if (reflectionGroup)
    {
        ImGui::Text("Selected: %s", reflectionGroup->getName().c_str());
        ImGui::TextDisabled("Scale the group box over the area to cover.");
        bool showProbes = reflectionGroup->getProbesVisible();
        if (ImGui::Checkbox("Show Probes##ReflectionProbeGroup", &showProbes))
        {
            reflectionGroup->setProbesVisible(showProbes);
            m->projectSaved = false;
            m->refreshWindowTitle();
        }
        bool staticMeshOnly = reflectionGroup->getStaticMeshOnly();
        if (ImGui::Checkbox("Static mesh only##ReflectionProbeGroup", &staticMeshOnly))
        {
            reflectionGroup->setStaticMeshOnly(staticMeshOnly);
            m->projectSaved = false;
            m->refreshWindowTitle();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Only render static meshes into this group's reflection cubemaps "
                              "when baking. Uncheck to include dynamic meshes.");
        if (ImGui::Button("Add Probe"))
            m->addReflectionProbeToSelectedGroup();
        ImGui::SameLine();
        if (ImGui::Button("Auto Add Probes"))
            m->autoAddReflectionProbesToSelectedGroup();
        ImGui::SameLine();
        if (ImGui::Button("Clear Probes"))
            m->clearReflectionProbesInSelectedGroup();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Removes every reflection probe from this group.");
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
