#include "panel_inspector.h"
#include "util.h"
#include "panel_project.h"
#include "panel_animator.h"
#include "commands.h"
#include "mainmenu.h"
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <regex>
#include <functional>
#include <unordered_set>
#include <GL/glew.h>
#include <glm/gtc/quaternion.hpp>
#include <kemena/kanimator.h>
#include <kemena/kanimationmask.h>
#include <kemena/kskelanimation.h>
#include <kemena/kdecal.h>

using namespace kemena;
namespace fs = std::filesystem;

// Forward declarations for file-local helpers used by drawShaderPreview()
static bool beginPropTable(kGuiManager *gui, const char *id);
static void propLabel(kGuiManager *gui, const char *label);

// Tag / Layer editor modals (defined at the bottom of this file).
static void drawListEditorModal(Manager *manager, const char *title, bool &open,
                                std::vector<std::string> &list, char *newBuf,
                                size_t newBufSize, bool (*addFn)(Manager *, const std::string &),
                                void (*removeFn)(Manager *, const std::string &),
                                bool lockFirst);
static void drawTagLayerEditorModals(Manager *manager);

// Builds a comma-separated preview of the layers selected in a bitmask.
static kString layerMaskPreview(const std::vector<std::string> &layers, uint32_t mask)
{
    kString out;
    for (size_t i = 0; i < layers.size() && i < 32; ++i)
    {
        if (mask & (1u << i))
        {
            if (!out.empty())
                out += ", ";
            out += layers[i];
        }
    }
    if (out.empty())
        out = "(None)";
    return out;
}

// Index of the lowest set bit in a layer mask, or -1 when empty.
static int lowestSetLayer(uint32_t mask)
{
    for (int i = 0; i < 32; ++i)
        if (mask & (1u << i))
            return i;
    return -1;
}

PanelInspector::PanelInspector(kGuiManager *setGuiManager, Manager *setManager)
{
    gui = setGuiManager;
    manager = setManager;

    kAssetManager *am = manager->getAssetManager();
    if (!am)
        return;

    auto loadIcon = [&](const char *res) -> ImTextureRef
    {
        kTexture2D *t = am->loadTexture2DFromResource(res, "icon", kTextureFormat::TEX_FORMAT_RGBA);
        return t ? (ImTextureRef)(intptr_t)t->getTextureID() : nullptr;
    };

    iconObjMesh = loadIcon("ICON_OBJECT_MESH");
    iconObjLight = loadIcon("ICON_OBJECT_LIGHT");
    iconObjCamera = loadIcon("ICON_OBJECT_CAMERA");
    iconObjAudio = loadIcon("ICON_OBJECT_AUDIO");
    iconObjAudioListener = loadIcon("ICON_OBJECT_AUDIO_LISTENER");
    iconObjScene = loadIcon("ICON_OBJECT_SCENE");
    iconObjTerrain = loadIcon("ICON_OBJECT_TERRAIN");
    iconObjPrefab = loadIcon("ICON_OBJECT_PREFAB");
    iconObjPrefabEdited = loadIcon("ICON_OBJECT_PREFAB_EDITED");
    iconObjParticle = loadIcon("ICON_OBJECT_PARTICLE");
    iconObjUi = loadIcon("ICON_OBJECT_GUI");

    iconFileModel = loadIcon("ICON_MODEL_FILE");
    iconFileImage = loadIcon("ICON_IMAGE_FILE");
    iconFileFolder = loadIcon("ICON_FOLDER_FILE");
    iconFileMaterial = loadIcon("ICON_MATERIAL_FILE");
    iconFilePrefab = loadIcon("ICON_PREFAB_FILE");
    iconFileAudio = loadIcon("ICON_AUDIO_FILE");
    iconFileVideo = loadIcon("ICON_VIDEO_FILE");
    iconFileScript = loadIcon("ICON_SCRIPT_FILE");
    iconFileText = loadIcon("ICON_TEXT_FILE");
    iconFileWorld = loadIcon("ICON_WORLD_FILE");
    iconFileOther = loadIcon("ICON_OTHER_FILE");
}

PanelInspector::~PanelInspector()
{
    delete shaderPreviewModel; // owns its renderer, world/scene, camera, light and sphere
    for (auto *t : previewDefaultTextures)
        delete t;
    delete previewShader;
    delete previewMat;

    delete modelPreview; // owns its renderer, world/scene, camera and light
    for (auto *m : modelViewDefaultMats)
        delete m;

    delete matViewMat;
    delete matPreview;

    delete animPreview;
    delete animPreviewMat;
    delete animPreviewAnimator;
    // animPreviewClip is owned by the asset manager, not us

    // Tear down the prefab preview's instantiated hierarchy before the widget.
    if (prefabPreview)
    {
        auto roots = prefabPreview->getContentObjects();
        for (kObject *o : roots)
        {
            prefabPreview->removeContentObject(o);
            if (manager)
                manager->deleteObjectRecursive(o);
        }
        delete prefabPreview;
        prefabPreview = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Shader preview helpers
// ---------------------------------------------------------------------------

void PanelInspector::loadPreviewParams(const std::string &uuid)
{
    // Reset to defaults
    prevDiffuse[0] = prevDiffuse[1] = prevDiffuse[2] = 1.0f;
    prevSpecular[0] = prevSpecular[1] = prevSpecular[2] = 1.0f;
    prevShininess = 32.0f;
    prevMetallic = 0.0f;
    prevRoughness = 0.5f;

    if (uuid.empty())
        return;
    try
    {
        fs::path p = fs::path(manager->baseDir) / "shader_preview_params.json";
        if (!fs::exists(p))
            return;
        std::ifstream f(p);
        if (!f.is_open())
            return;
        nlohmann::json j;
        f >> j;
        if (!j.contains(uuid))
            return;
        auto &s = j[uuid];
        if (s.contains("diffuse") && s["diffuse"].is_array() && s["diffuse"].size() >= 3)
        {
            prevDiffuse[0] = s["diffuse"][0];
            prevDiffuse[1] = s["diffuse"][1];
            prevDiffuse[2] = s["diffuse"][2];
        }
        if (s.contains("specular") && s["specular"].is_array() && s["specular"].size() >= 3)
        {
            prevSpecular[0] = s["specular"][0];
            prevSpecular[1] = s["specular"][1];
            prevSpecular[2] = s["specular"][2];
        }
        if (s.contains("shininess"))
            prevShininess = s["shininess"].get<float>();
        if (s.contains("metallic"))
            prevMetallic = s["metallic"].get<float>();
        if (s.contains("roughness"))
            prevRoughness = s["roughness"].get<float>();
    }
    catch (...)
    {
    }
}

void PanelInspector::savePreviewParams(const std::string &uuid)
{
    if (uuid.empty())
        return;
    try
    {
        fs::path p = fs::path(manager->baseDir) / "shader_preview_params.json";
        nlohmann::json j;
        if (fs::exists(p))
        {
            std::ifstream f(p);
            if (f.is_open())
            {
                try
                {
                    f >> j;
                }
                catch (...)
                {
                }
            }
        }
        j[uuid]["diffuse"] = {prevDiffuse[0], prevDiffuse[1], prevDiffuse[2]};
        j[uuid]["specular"] = {prevSpecular[0], prevSpecular[1], prevSpecular[2]};
        j[uuid]["shininess"] = prevShininess;
        j[uuid]["metallic"] = prevMetallic;
        j[uuid]["roughness"] = prevRoughness;
        std::ofstream f(p);
        if (f.is_open())
            f << j.dump(4);
    }
    catch (...)
    {
    }
}

void PanelInspector::applyPreviewParams()
{
    if (!previewMat)
        return;
    previewMat->setDiffuseColor(kVec3(prevDiffuse[0], prevDiffuse[1], prevDiffuse[2]));
    previewMat->setAmbientColor(kVec3(prevDiffuse[0] * 0.08f, prevDiffuse[1] * 0.08f, prevDiffuse[2] * 0.08f));
    previewMat->setSpecularColor(kVec3(prevSpecular[0], prevSpecular[1], prevSpecular[2]));
    previewMat->setShininess(prevShininess);
    previewMat->setMetallic(prevMetallic);
    previewMat->setRoughness(prevRoughness);
}

void PanelInspector::rebuildPreviewShader()
{
    for (auto *t : previewDefaultTextures)
        delete t;
    previewDefaultTextures.clear();
    delete previewShader;
    delete previewMat;
    previewShader = nullptr;
    previewMat = nullptr;
    prevValid = false;

    if (prevGlsl.empty())
        return;

    if (!shaderPreviewModel)
    {
        shaderPreviewModel = new ModelPreview(manager->getAssetManager());
        shaderPreviewModel->alwaysRenderScene = true;
        shaderPreviewModel->camDist = 3.0f;
        shaderPreviewModel->setMesh(kMeshGenerator::generateSphere(1.0f, 32, 32), true);
    }
    if (!shaderPreviewModel->getMesh())
        return;

    previewShader = new kShader();
    previewShader->loadGlslCode(prevGlsl);
    if (previewShader->getShaderProgram() == 0)
    {
        delete previewShader;
        previewShader = nullptr;
        return;
    }

    previewMat = new kMaterial();
    previewMat->setShader(previewShader);
    applyPreviewParams();

    // Bind a 1×1 white placeholder for every sampler2D in the shader so that
    // stale GL texture units from the main scene render don't bleed through.
    static const uint8_t white[4] = {255, 255, 255, 255};
    std::regex re(R"(uniform\s+sampler2D\s+(\w+)\s*;)");
    std::sregex_iterator it(prevGlsl.begin(), prevGlsl.end(), re);
    for (; it != std::sregex_iterator(); ++it)
    {
        const std::string samplerName = (*it)[1].str();

        uint32_t texId = 0;
        glGenTextures(1, &texId);
        glBindTexture(GL_TEXTURE_2D, texId);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, 0);

        kTexture2D *t = new kTexture2D();
        t->setTextureID(texId);
        t->setTextureName(samplerName);
        t->setType(kTextureType::TEX_TYPE_2D);
        previewDefaultTextures.push_back(t);
        previewMat->addTexture(t);
    }

    shaderPreviewModel->getMesh()->setMaterial(previewMat);
    prevValid = true;
}

void PanelInspector::drawShaderPreview()
{
    if (!shaderPreviewModel)
    {
        shaderPreviewModel = new ModelPreview(manager->getAssetManager());
        // Render the whole scene so the material stays readable when the light
        // is toggled off, and start lit like the material viewer.
        shaderPreviewModel->alwaysRenderScene = true;
        shaderPreviewModel->setLit(true);
        shaderPreviewModel->resetView();
        shaderPreviewModel->camDist = 3.0f;
        shaderPreviewModel->setMesh(kMeshGenerator::generateSphere(1.0f, 32, 32), true);
    }

    const auto &ps = manager->shaderPreview;

    // UUID changed: save old params, load new, invalidate shader
    if (ps.uuid != prevUuid)
    {
        if (!prevUuid.empty())
            savePreviewParams(prevUuid);
        prevUuid = ps.uuid;
        loadPreviewParams(prevUuid);
        prevGlsl.clear();
        prevValid = false;
    }

    // GLSL changed: rebuild shader/material
    if (!ps.glslSource.empty() && ps.glslSource != prevGlsl)
    {
        prevGlsl = ps.glslSource;
        rebuildPreviewShader();
    }

    // -----------------------------------------------------------------------
    // Header
    // -----------------------------------------------------------------------
    gui->textDisabled("Shader Preview");
    if (!ps.shaderType.empty())
    {
        ImGui::SameLine(0, 6.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.40f, 0.80f, 0.45f, 1.0f));
        ImGui::Text("(%s)", ps.shaderType.c_str());
        ImGui::PopStyleColor();
    }
    gui->spacing();

    // -----------------------------------------------------------------------
    // Preview area
    // -----------------------------------------------------------------------
    if (prevValid && shaderPreviewModel)
    {
        applyPreviewParams();
        shaderPreviewModel->render();
        shaderPreviewModel->draw("##shaderPreview");
    }
    else
    {
        // Placeholder with a compile hint (same framing as the shared widget).
        float avail = ImGui::GetContentRegionAvail().x;
        float sz = std::min(std::max(avail, 1.0f), 256.0f);
        float ox = std::max((avail - sz) * 0.5f, 0.0f);

        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
        ImVec2 screenPos = ImGui::GetCursorScreenPos();
        dl->AddRectFilled(screenPos, ImVec2(screenPos.x + sz, screenPos.y + sz),
                          IM_COL32(28, 28, 32, 255));
        dl->AddRect(screenPos, ImVec2(screenPos.x + sz, screenPos.y + sz),
                    IM_COL32(60, 60, 75, 200));
        const char *msg = ps.glslSource.empty()
                              ? "Compile shader to preview"
                              : "Shader compile error";
        ImVec2 ts = ImGui::CalcTextSize(msg);
        dl->AddText(
            ImVec2(screenPos.x + (sz - ts.x) * 0.5f,
                   screenPos.y + (sz - ts.y) * 0.5f),
            IM_COL32(110, 115, 140, 200), msg);
        ImGui::InvisibleButton("##shaderPreview", ImVec2(sz, sz));
    }

    gui->spacing();
    gui->separator();
    gui->spacing();

    // -----------------------------------------------------------------------
    // Preview parameters
    // -----------------------------------------------------------------------
    const std::string &type = ps.shaderType;
    bool changed = false;

    if (gui->collapsingHeader("Preview Parameters", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (!beginPropTable(gui, "ShaderPrevTable"))
            return;

        if (type == "Flat")
        {
            propLabel(gui, "Color");
            if (ImGui::ColorEdit3("##PrevFlatColor", prevDiffuse))
                changed = true;
        }
        else
        {
            propLabel(gui, "Albedo");
            if (ImGui::ColorEdit3("##PrevAlbedo", prevDiffuse))
                changed = true;
        }

        if (type == "Phong")
        {
            propLabel(gui, "Specular");
            if (ImGui::ColorEdit3("##PrevSpec", prevSpecular))
                changed = true;
            propLabel(gui, "Shininess");
            if (ImGui::DragFloat("##PrevShine", &prevShininess, 0.5f, 0.0f, 512.0f))
                changed = true;
        }
        else if (type == "PBR" || type.empty())
        {
            propLabel(gui, "Metallic");
            if (ImGui::DragFloat("##PrevMetal", &prevMetallic, 0.01f, 0.0f, 1.0f))
                changed = true;
            propLabel(gui, "Roughness");
            if (ImGui::DragFloat("##PrevRough", &prevRoughness, 0.01f, 0.0f, 1.0f))
                changed = true;
        }

        gui->tableEnd();
    }

    if (changed)
        savePreviewParams(prevUuid);
}

// ---------------------------------------------------------------------------
// Model viewer
// ---------------------------------------------------------------------------

void PanelInspector::applyDefaultMaterial(kMesh *mesh, kShader *defaultShader)
{
    if (!mesh || !defaultShader)
        return;
    kMaterial *mat = mesh->getMaterial();
    if (!mat || !mat->getShader() || mat->getShader()->getShaderProgram() == 0)
    {
        kMaterial *def = new kMaterial();
        def->setShader(defaultShader);
        def->setDiffuseColor(kVec3(1.0f));
        def->setAmbientColor(kVec3(1.0f));
        def->setSpecularColor(kVec3(1.0f));
        def->setShininess(32.0f);
        mesh->setMaterial(def, false); // false = don't override children
        modelViewDefaultMats.push_back(def);
    }
    for (kObject *child : mesh->getChildren())
        if (child->getType() == kNodeType::NODE_TYPE_MESH)
            applyDefaultMaterial(static_cast<kMesh *>(child), defaultShader);
}

void PanelInspector::drawModelViewer(const PanelProject::SelectedProjectAsset &asset)
{
    if (!modelPreview)
        modelPreview = new ModelPreview(manager->getAssetManager());

    // Reload the mesh when the selection changes.
    if (asset.uuid != modelViewUuid)
    {
        modelViewUuid = asset.uuid;

        modelPreview->clearMesh();
        for (auto *m : modelViewDefaultMats)
            delete m;
        modelViewDefaultMats.clear();

        modelPreview->resetView();
        modelPreview->setLit(false);

        if (!asset.uuid.empty() && manager->getAssetManager())
        {
            // A mesh-instance asset has no imported mesh of its own; preview
            // the source mesh it references.
            kString previewUuid = asset.uuid;
            if (asset.fileType == "meshInstance")
                previewUuid = manager->getMeshInstanceSourceUuid(asset.uuid);

            fs::path glbPath = manager->projectPath / "Library" / "ImportedAssets" / (previewUuid + ".glb");
            if (fs::exists(glbPath))
            {
                kAssetManager *am = manager->getAssetManager();
                kMesh *mesh = am->loadMesh(glbPath.generic_string());
                if (mesh)
                {
                    modelPreview->setMesh(mesh);
                    kShader *defShader = am->loadGlslFromResource("SHADER_MESH_PHONG");
                    applyDefaultMaterial(mesh, defShader);
                    modelPreview->frameToContent();
                }
            }
        }
    }

    modelPreview->render();
    modelPreview->draw("##modelViewer");

    gui->spacing();
    gui->separator();
    gui->spacing();
}

// ---------------------------------------------------------------------------
// Prefab viewer
// ---------------------------------------------------------------------------

void PanelInspector::drawPrefabPreview(const PanelProject::SelectedProjectAsset &asset)
{
    if (!prefabPreview)
    {
        prefabPreview = new ModelPreview(manager->getAssetManager());
        // Render the whole scene (a prefab is a hierarchy, not a single mesh).
        prefabPreview->alwaysRenderScene = true;
        prefabPreview->setLit(true);
    }

    if (asset.uuid != prefabViewUuid)
    {
        prefabViewUuid = asset.uuid;

        // Drop the previously instantiated hierarchy.
        auto roots = prefabPreview->getContentObjects(); // copy — removal mutates
        for (kObject *o : roots)
        {
            prefabPreview->removeContentObject(o);
            if (manager)
                manager->deleteObjectRecursive(o);
        }
        prefabPreview->clearMesh();
        prefabPreview->resetView();

        fs::path prefabPath;
        auto it = manager->fileMap.find(asset.uuid);
        if (it != manager->fileMap.end())
            prefabPath = manager->projectPath / "Assets" / it->second.path;

        if (!prefabPath.empty() && fs::exists(prefabPath))
        {
            // Ensure the preview scene/world exist before spawning into them.
            prefabPreview->render();
            kObject *root = manager->loadPrefabPreview(prefabPath,
                                                       prefabPreview->getScene(),
                                                       prefabPreview->getWorld());
            if (root)
            {
                prefabPreview->addContentObject(root);
                prefabPreview->frameToContent();
            }
        }
    }

    prefabPreview->render();
    prefabPreview->draw("##prefabViewer");

    gui->spacing();
    gui->separator();
    gui->spacing();
}

// ---------------------------------------------------------------------------
// Material viewer
// ---------------------------------------------------------------------------

void PanelInspector::rebuildMatViewMaterial(const nlohmann::json &matJson)
{
    delete matViewMat; // inspector owns the preview material (shader/textures are shared)
    matViewMat = nullptr;
    if (!matPreview || !matPreview->getMesh())
        return;
    if (!matJson.is_object())
        return;

    matViewMat = manager->buildMaterialFromJson(matJson);
    if (matViewMat)
        matPreview->getMesh()->setMaterial(matViewMat);
}

void PanelInspector::drawMaterialViewer(const PanelProject::SelectedProjectAsset &asset)
{
    if (!matPreview)
    {
        matPreview = new ModelPreview(manager->getAssetManager());
        // Material previews always render the whole scene, so a material's
        // ambient response stays visible when the light is switched off.
        matPreview->alwaysRenderScene = true;
        matPreview->setLit(true);
        matPreview->resetView();
        matPreview->camDist = 3.0f;
        // Unit sphere the material is applied to; owned by the preview.
        matPreview->setMesh(kMeshGenerator::generateSphere(1.0f, 32, 32), true);
    }

    // Rebuild when the inspector's live JSON changes (UUID change or any property edit)
    bool uuidChanged = (matInspUuid != matViewUuid);
    if (uuidChanged)
    {
        matPreview->resetView();
        matPreview->setLit(true);
        matPreview->camDist = 3.0f;
        matViewUuid = matInspUuid;
    }
    if ((uuidChanged || matInspVersion != matViewVersion) && !matInspUuid.empty())
    {
        matViewVersion = matInspVersion;
        rebuildMatViewMaterial(matInspJson);
    }

    matPreview->render();
    matPreview->draw("##matViewer");

    gui->spacing();
    gui->separator();
    gui->spacing();
}

ImTextureRef PanelInspector::getFileTypeIcon(const kString &fileType) const
{
    if (fileType == "mesh" || fileType == "meshInstance")
        return iconFileModel;
    if (fileType == "image")
        return iconFileImage;
    if (fileType == "material")
        return iconFileMaterial;
    if (fileType == "prefab")
        return iconFilePrefab;
    if (fileType == "audio")
        return iconFileAudio;
    if (fileType == "video")
        return iconFileVideo;
    if (fileType == "script")
        return iconFileScript;
    if (fileType == "cinematic" || fileType == "animation")
        return iconFileOther;
    if (fileType == "text")
        return iconFileText;
    if (fileType == "world")
        return iconFileWorld;
    return iconFileOther;
}

static void drawInlineIcon(ImTextureRef icon, const char *tooltip = nullptr, float size = 16.0f)
{
    if (icon == nullptr)
        return;
    float pad = (ImGui::GetFrameHeight() - size) * 0.5f;
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + pad);
    ImGui::Image(icon, ImVec2(size, size));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - pad);
    if (tooltip && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", tooltip);
}

// ---------------------------------------------------------------------------
// Table helpers
// ---------------------------------------------------------------------------

static bool beginPropTable(kGuiManager *gui, const char *id)
{
    if (!gui->tableStart(id, 2, ImGuiTableFlags_SizingStretchProp))
        return false;
    gui->tableSetupColumn("L", ImGuiTableColumnFlags_WidthFixed, 80.0f);
    gui->tableSetupColumn("V", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

// ---------------------------------------------------------------------------
// Inspector property clipboard + right-click context menus
//
// Copy/paste is supported at three granularities:
//   * an individual component of a vector / colour field (e.g. Position X)
//   * a whole property (e.g. Position)
//   * a whole section (e.g. Transform / Mesh)
//
// The clipboard lives at file scope so it survives a change of selection:
// copy from one object, select another object, then paste.
// ---------------------------------------------------------------------------

namespace
{
enum class PropClipKind
{
    None = 0,
    Number,
    Int,
    Vec2,
    Vec3,
    Vec4,
    Bool,
    Section
};

struct PropClipboard
{
    PropClipKind kind = PropClipKind::None;
    std::string label;
    nlohmann::json value;
};

PropClipboard g_propClip;

// Per-row state shared between propLabel() and the widget helper drawn after it.
std::string g_propRowKey;
bool g_propRowKeyValid = false;
bool g_propMenuRequested = false;
ImVec2 g_propMenuPos(0.0f, 0.0f);
bool g_propLastPasted = false;

// Per-section state used by section-wide copy / paste.
bool g_propSectionActive = false;
std::string g_propSectionName;
std::map<std::string, int> g_propSectionKeyCounts;
nlohmann::json g_propSectionCaptured = nlohmann::json::object();
bool g_propSectionCopyRequested = false;
nlohmann::json g_propSectionPasteMap = nlohmann::json();

std::string propIdToLabel(const char *id)
{
    std::string s = id ? id : "";
    size_t pos = s.find("##");
    if (pos == 0)
        s = s.substr(2);
    else if (pos != std::string::npos)
        s = s.substr(0, pos);
    else if (!s.empty() && s[0] == '#')
        s.erase(0, 1);
    if (s.empty())
        s = "Value";
    return s;
}

PropClipKind propClipFloatKind(int count)
{
    switch (count)
    {
    case 2: return PropClipKind::Vec2;
    case 3: return PropClipKind::Vec3;
    case 4: return PropClipKind::Vec4;
    default: return PropClipKind::None;
    }
}

bool propClipIsNumber()
{
    return g_propClip.kind == PropClipKind::Number && g_propClip.value.is_number();
}

bool propClipIsBool()
{
    return g_propClip.kind == PropClipKind::Bool && g_propClip.value.is_boolean();
}

bool propClipIsInt()
{
    return g_propClip.kind == PropClipKind::Int && g_propClip.value.is_number_integer();
}

bool propClipIsFloats(int count)
{
    return g_propClip.kind == propClipFloatKind(count) &&
           g_propClip.value.is_array() &&
           (int)g_propClip.value.size() == count;
}

void propClipSetText(const nlohmann::json &value)
{
    if (value.is_string())
        ImGui::SetClipboardText(value.get_ref<const std::string &>().c_str());
    else
        ImGui::SetClipboardText(value.dump().c_str());
}

void propClipCopyNumber(const std::string &label, float v)
{
    g_propClip.kind = PropClipKind::Number;
    g_propClip.label = label;
    g_propClip.value = v;
    propClipSetText(g_propClip.value);
}

bool propClipPasteNumber(float &out)
{
    if (!propClipIsNumber())
        return false;
    out = g_propClip.value.get<float>();
    return true;
}

void propClipCopyBool(const std::string &label, bool v)
{
    g_propClip.kind = PropClipKind::Bool;
    g_propClip.label = label;
    g_propClip.value = v;
    propClipSetText(g_propClip.value);
}

bool propClipPasteBool(bool &out)
{
    if (!propClipIsBool())
        return false;
    out = g_propClip.value.get<bool>();
    return true;
}

void propClipCopyInt(const std::string &label, int v)
{
    g_propClip.kind = PropClipKind::Int;
    g_propClip.label = label;
    g_propClip.value = v;
    propClipSetText(g_propClip.value);
}

bool propClipPasteInt(int &out)
{
    if (!propClipIsInt())
        return false;
    out = g_propClip.value.get<int>();
    return true;
}

void propClipCopyFloats(const std::string &label, const float *v, int count)
{
    PropClipKind kind = propClipFloatKind(count);
    if (kind == PropClipKind::None)
        return;
    g_propClip.kind = kind;
    g_propClip.label = label;
    g_propClip.value = nlohmann::json::array();
    for (int i = 0; i < count; ++i)
        g_propClip.value.push_back(v[i]);
    propClipSetText(g_propClip.value);
}

bool propClipPasteFloats(float *v, int count)
{
    if (!propClipIsFloats(count))
        return false;
    for (int i = 0; i < count; ++i)
    {
        if (!g_propClip.value[i].is_number())
            return false;
    }
    float tmp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (int i = 0; i < count; ++i)
        tmp[i] = g_propClip.value[i].get<float>();
    for (int i = 0; i < count; ++i)
        v[i] = tmp[i];
    return true;
}

bool propJsonToFloatArray(const nlohmann::json &j, float *out, int count)
{
    if (!j.is_array() || (int)j.size() != count)
        return false;
    for (int i = 0; i < count; ++i)
        if (!j[i].is_number())
            return false;
    for (int i = 0; i < count; ++i)
        out[i] = j[i].get<float>();
    return true;
}

// Generates a per-section key. Repeated captions within the same section get a
// "#2", "#3"... suffix so a section copy never collides between two rows that
// share a caption (e.g. three "Bright Threshold" rows in the Camera section).
std::string propSectionKeyFor(const std::string &key)
{
    if (!g_propSectionActive)
        return key;
    int count = ++g_propSectionKeyCounts[key];
    if (count <= 1)
        return key;
    return key + "#" + std::to_string(count);
}

void propSectionCapture(const std::string &secKey, const nlohmann::json &value)
{
    if (!g_propSectionActive)
        return;
    g_propSectionCaptured[secKey] = value;
}

bool propSectionTryPaste(const std::string &secKey, nlohmann::json &out)
{
    if (!g_propSectionActive || !g_propSectionPasteMap.is_object())
        return false;
    auto it = g_propSectionPasteMap.find(secKey);
    if (it == g_propSectionPasteMap.end())
        return false;
    out = *it;
    g_propSectionPasteMap.erase(it);
    return true;
}

void endPropSection()
{
    if (!g_propSectionActive)
        return;

    if (g_propSectionCopyRequested)
    {
        g_propClip.kind = PropClipKind::Section;
        g_propClip.label = g_propSectionName;
        g_propClip.value = g_propSectionCaptured;
        if (g_propClip.value.is_object() && !g_propClip.value.empty())
            propClipSetText(g_propClip.value);
    }

    g_propSectionActive = false;
    g_propSectionName.clear();
    g_propSectionKeyCounts.clear();
    g_propSectionCaptured = nlohmann::json::object();
    g_propSectionCopyRequested = false;
    g_propSectionPasteMap = nlohmann::json();
    g_propRowKeyValid = false;
    g_propMenuRequested = false;
}

// Ends a property table and drops any caption that was not consumed by a
// property helper (e.g. a Material combo row), so a later unlabelled widget
// cannot accidentally inherit the previous row's clipboard key.
void propTableEnd(kGuiManager *gui)
{
    g_propRowKeyValid = false;
    g_propMenuRequested = false;
    gui->tableEnd();
}

bool drawPropScalarMenu(const std::string &label, float *v)
{
    bool changed = false;
    if (ImGui::MenuItem(("Copy " + label).c_str()))
        propClipCopyNumber(label, *v);
    if (ImGui::MenuItem(("Paste " + label).c_str(), nullptr, false, propClipIsNumber()))
    {
        float nv = *v;
        if (propClipPasteNumber(nv))
        {
            *v = nv;
            changed = true;
        }
    }
    return changed;
}

bool drawPropBoolMenu(const std::string &label, bool *v)
{
    bool changed = false;
    if (ImGui::MenuItem(("Copy " + label).c_str()))
        propClipCopyBool(label, *v);
    if (ImGui::MenuItem(("Paste " + label).c_str(), nullptr, false, propClipIsBool()))
    {
        bool nv = *v;
        if (propClipPasteBool(nv))
        {
            *v = nv;
            changed = true;
        }
    }
    return changed;
}

bool drawPropIntMenu(const std::string &label, int *v)
{
    bool changed = false;
    if (ImGui::MenuItem(("Copy " + label).c_str()))
        propClipCopyInt(label, *v);
    if (ImGui::MenuItem(("Paste " + label).c_str(), nullptr, false, propClipIsInt()))
    {
        int nv = *v;
        if (propClipPasteInt(nv))
        {
            *v = nv;
            changed = true;
        }
    }
    return changed;
}

bool drawPropVecMenu(const std::string &label, float *v, int count, int activeComp,
                     const char *const *compNames = nullptr)
{
    static const char *defaultCompNames[4] = {"X", "Y", "Z", "W"};
    if (compNames == nullptr)
        compNames = defaultCompNames;

    bool changed = false;

    auto drawComponent = [&](int i)
    {
        std::string compLabel = label + " " + compNames[i];
        if (ImGui::MenuItem(("Copy " + compLabel).c_str()))
            propClipCopyNumber(compLabel, v[i]);
        if (ImGui::MenuItem(("Paste " + compLabel).c_str(), nullptr, false, propClipIsNumber()))
        {
            float nv = v[i];
            if (propClipPasteNumber(nv))
            {
                v[i] = nv;
                changed = true;
            }
        }
    };

    auto drawWhole = [&]()
    {
        if (ImGui::MenuItem(("Copy " + label).c_str()))
            propClipCopyFloats(label, v, count);
        if (ImGui::MenuItem(("Paste " + label).c_str(), nullptr, false, propClipIsFloats(count)))
        {
            if (propClipPasteFloats(v, count))
                changed = true;
        }
    };

    if (activeComp >= 0 && activeComp < count)
    {
        drawComponent(activeComp);
        ImGui::Separator();
    }
    drawWhole();
    ImGui::Separator();
    for (int i = 0; i < count; ++i)
    {
        if (i == activeComp)
            continue;
        drawComponent(i);
    }
    return changed;
}

// --- Property widget helpers ------------------------------------------------
// These mirror kGuiManager drag/colour/checkbox widgets but attach the
// copy/paste context menu and participate in section copy/paste.

bool propFieldFloat(const char *id, float *v, float speed = 1.0f, float min = 0.0f,
                    float max = 0.0f, const char *fmt = "%.3f")
{
    g_propLastPasted = false;
    bool changed = ImGui::DragFloat(id, v, speed, min, max, fmt);

    // Capture item state before any popup menu items overwrite LastItemData.
    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropScalarMenu(key, v))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        if (jv.is_number())
        {
            *v = jv.get<float>();
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, *v);
    return changed;
}

bool propFieldVecN(const char *id, float *v, int count, float speed, float min, float max,
                   const char *fmt, const char *const *compNames)
{
    g_propLastPasted = false;
    bool changed = false;
    if (count == 2)
        changed = ImGui::DragFloat2(id, v, speed, min, max, fmt);
    else if (count == 4)
        changed = ImGui::DragFloat4(id, v, speed, min, max, fmt);
    else
        changed = ImGui::DragFloat3(id, v, speed, min, max, fmt);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();
    ImVec2 itemMin = ImGui::GetItemRectMin();
    ImVec2 itemMax = ImGui::GetItemRectMax();

    int activeComp = -1;
    if (widgetRightClicked && count > 1)
    {
        float w = (itemMax.x - itemMin.x) / (float)count;
        if (w > 0.0f)
        {
            int c = (int)((ImGui::GetIO().MousePos.x - itemMin.x) / w);
            activeComp = std::clamp(c, 0, count - 1);
        }
    }

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropVecMenu(key, v, count, activeComp, compNames))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        float tmp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (propJsonToFloatArray(jv, tmp, count))
        {
            for (int i = 0; i < count; ++i)
                v[i] = tmp[i];
            changed = true;
            g_propLastPasted = true;
        }
    }

    nlohmann::json cap = nlohmann::json::array();
    for (int i = 0; i < count; ++i)
        cap.push_back(v[i]);
    propSectionCapture(secKey, cap);
    return changed;
}

bool propFieldVec2(const char *id, float v[2], float speed = 1.0f, float min = 0.0f,
                   float max = 0.0f, const char *fmt = "%.3f")
{
    return propFieldVecN(id, v, 2, speed, min, max, fmt, nullptr);
}

bool propFieldVec3(const char *id, float v[3], float speed = 1.0f, float min = 0.0f,
                   float max = 0.0f, const char *fmt = "%.3f")
{
    return propFieldVecN(id, v, 3, speed, min, max, fmt, nullptr);
}

bool propFieldColor3(const char *id, float v[3])
{
    static const char *channelNames[4] = {"R", "G", "B", "A"};
    g_propLastPasted = false;
    bool changed = ImGui::ColorEdit3(id, v);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropVecMenu(key, v, 3, -1, channelNames))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        float tmp[3] = {0.0f, 0.0f, 0.0f};
        if (propJsonToFloatArray(jv, tmp, 3))
        {
            for (int i = 0; i < 3; ++i)
                v[i] = tmp[i];
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, nlohmann::json::array({v[0], v[1], v[2]}));
    return changed;
}

bool propFieldColor4(const char *id, float v[4])
{
    static const char *channelNames[4] = {"R", "G", "B", "A"};
    g_propLastPasted = false;
    bool changed = ImGui::ColorEdit4(id, v);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropVecMenu(key, v, 4, -1, channelNames))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        float tmp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (propJsonToFloatArray(jv, tmp, 4))
        {
            for (int i = 0; i < 4; ++i)
                v[i] = tmp[i];
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, nlohmann::json::array({v[0], v[1], v[2], v[3]}));
    return changed;
}

bool propFieldBool(const char *id, bool *v)
{
    g_propLastPasted = false;
    bool changed = ImGui::Checkbox(id, v);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropBoolMenu(key, v))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        if (jv.is_boolean())
        {
            *v = jv.get<bool>();
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, *v);
    return changed;
}

bool propFieldSliderFloat(const char *id, float *v, float min, float max, const char *fmt = "%.3f")
{
    g_propLastPasted = false;
    bool changed = ImGui::SliderFloat(id, v, min, max, fmt);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropScalarMenu(key, v))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        if (jv.is_number())
        {
            *v = jv.get<float>();
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, *v);
    return changed;
}

bool propFieldInt(const char *id, int *v, float speed = 1.0f, int min = 0, int max = 0,
                  const char *fmt = "%d")
{
    g_propLastPasted = false;
    bool changed = ImGui::DragInt(id, v, speed, min, max, fmt);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropIntMenu(key, v))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        if (jv.is_number())
        {
            *v = (int)std::lround(jv.get<double>());
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, *v);
    return changed;
}

bool propFieldSliderInt(const char *id, int *v, int min, int max, const char *fmt = "%d")
{
    g_propLastPasted = false;
    bool changed = ImGui::SliderInt(id, v, min, max, fmt);

    bool widgetHovered = ImGui::IsItemHovered();
    bool widgetRightClicked = widgetHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGuiID widgetId = ImGui::GetItemID();

    std::string key = (g_propRowKeyValid && !g_propRowKey.empty()) ? g_propRowKey : propIdToLabel(id);
    g_propRowKeyValid = false;
    std::string secKey = propSectionKeyFor(key);

    bool openMenu = g_propMenuRequested || widgetRightClicked;
    g_propMenuRequested = false;
    if (openMenu)
        g_propMenuPos = ImGui::GetIO().MousePos;

    ImGui::PushID((int)(widgetId & 0x7FFFFFFF));
    if (openMenu)
        ImGui::OpenPopup("##PropCtx");
    if (openMenu || ImGui::IsPopupOpen("##PropCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##PropCtx"))
    {
        if (drawPropIntMenu(key, v))
            changed = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    nlohmann::json jv;
    if (propSectionTryPaste(secKey, jv))
    {
        if (jv.is_number())
        {
            *v = (int)std::lround(jv.get<double>());
            changed = true;
            g_propLastPasted = true;
        }
    }

    propSectionCapture(secKey, *v);
    return changed;
}

} // namespace

static void propLabel(kGuiManager *gui, const char *label)
{
    // A caption is only valid for the widget drawn directly after it.
    g_propMenuRequested = false;
    g_propRowKeyValid = false;

    gui->tableNextRow();
    gui->tableSetColumnIndex(0);
    gui->alignTextToFramePadding();

    ImVec2 labelMin = ImGui::GetCursorScreenPos();
    std::string labelStr = label ? label : "";
    ImVec2 labelSize = ImGui::CalcTextSize(labelStr.c_str());

    gui->text(label);
    if (gui->isItemHovered() && gui->calcTextSize(label).x > gui->getColumnWidth())
    {
        gui->beginTooltip();
        gui->textUnformatted(label);
        gui->endTooltip();
    }

    // Right-clicking the caption opens the copy/paste menu for the widget
    // drawn next in column 1 (the helper consumes g_propMenuRequested).
    if (!labelStr.empty() &&
        ImGui::IsMouseHoveringRect(labelMin,
            ImVec2(labelMin.x + labelSize.x, labelMin.y + labelSize.y)) &&
        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Right))
    {
        g_propMenuRequested = true;
        g_propMenuPos = ImGui::GetIO().MousePos;
    }

    g_propRowKey = labelStr;
    g_propRowKeyValid = true;

    gui->tableSetColumnIndex(1);
    gui->setNextItemWidth(-FLT_MIN);
}

// Collapsing section header whose title turns orange when the section's
// properties differ from the prefab template (dirty). Also hosts the
// section-wide Copy Section / Paste Section context menu.
static bool sectionHeader(kGuiManager *gui, const char *label, bool dirty)
{
    endPropSection();

    if (dirty)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.0f, 1.0f)); // yellow/orange
    bool open = gui->collapsingHeader(label, ImGuiTreeNodeFlags_DefaultOpen);
    if (dirty)
        ImGui::PopStyleColor();

    bool headerHovered = gui->isItemHovered();
    bool rightClicked = headerHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    if (rightClicked)
        g_propMenuPos = ImGui::GetIO().MousePos;

    bool copyReq = false;
    bool pasteReq = false;
    ImGui::PushID(label);
    if (rightClicked)
        ImGui::OpenPopup("##SectionCtx");
    if (rightClicked || ImGui::IsPopupOpen("##SectionCtx"))
        ImGui::SetNextWindowPos(g_propMenuPos, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("##SectionCtx"))
    {
        if (ImGui::MenuItem("Copy Section", nullptr, false, open))
            copyReq = true;
        bool canPaste = open &&
                        g_propClip.kind == PropClipKind::Section &&
                        g_propClip.value.is_object() &&
                        !g_propClip.value.empty();
        if (ImGui::MenuItem("Paste Section", nullptr, false, canPaste))
            pasteReq = true;
        ImGui::EndPopup();
    }
    ImGui::PopID();

    if (open)
    {
        g_propSectionActive = true;
        g_propSectionName = label ? label : "";
        g_propSectionKeyCounts.clear();
        g_propSectionCaptured = nlohmann::json::object();
        g_propSectionCopyRequested = copyReq;
        g_propSectionPasteMap = pasteReq ? g_propClip.value : nlohmann::json();
    }
    else
    {
        g_propSectionActive = false;
        g_propSectionName.clear();
        g_propSectionKeyCounts.clear();
        g_propSectionCaptured = nlohmann::json::object();
        g_propSectionCopyRequested = false;
        g_propSectionPasteMap = nlohmann::json();
    }

    return open;
}

// ---------------------------------------------------------------------------
// Transform section
// ---------------------------------------------------------------------------
static void drawTransformSection(kGuiManager *gui, kObject *obj, Manager *mgr)
{
    if (!sectionHeader(gui, "Transform", false))
        return;

    bool isStatic = obj->getStatic();

    // Show a hint when the object is static — its transform can still be edited
    // in the editor for authoring, but runtime scripts/physics cannot move it.

    if (!beginPropTable(gui, "TfmTable"))
        return;

    // --- Position ---
    {
        static kVec3 s_posBefore;

        kVec3 pos = obj->getPosition();
        kVec3 posPreEdit = pos;
        float p[3] = {pos.x, pos.y, pos.z};

        propLabel(gui, "Position");
        bool posPasted = false;
        if (propFieldVec3("##Pos", p, 0.1f))
        {
            // Use force-setter so the editor can always author the transform.
            obj->setPositionForced(kVec3(p[0], p[1], p[2]));
            mgr->dirtySceneOctrees();
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
            posPasted = g_propLastPasted;
        }
        if (gui->isItemActivated())
            s_posBefore = posPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            kVec3 after = obj->getPosition();
            kVec3 before = s_posBefore;
            kObject *cap = obj;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setPositionForced(before); },
                [cap, after]()
                { cap->setPositionForced(after); }));
        }
        else if (posPasted)
        {
            kVec3 after = obj->getPosition();
            kVec3 before = posPreEdit;
            kObject *cap = obj;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setPositionForced(before); },
                [cap, after]()
                { cap->setPositionForced(after); }));
        }
    }

    // --- Rotation ---
    {
        static kVec3 s_rotBefore;

        kVec3 euler = obj->getRotationEuler();
        kVec3 eulerPreEdit = euler;
        float r[3] = {euler.x, euler.y, euler.z};
        for (int i = 0; i < 3; i++)
            if (r[i] == 0.0f)
                r[i] = 0.0f;

        propLabel(gui, "Rotation");
        bool rotPasted = false;
        if (propFieldVec3("##Rot", r, 0.5f))
        {
            // Use force-setter so the editor can always author the transform.
            obj->setRotationForced(kQuat(glm::radians(kVec3(r[0], r[1], r[2]))));
            mgr->dirtySceneOctrees();
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
            rotPasted = g_propLastPasted;
        }
        if (gui->isItemActivated())
            s_rotBefore = eulerPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            kVec3 after = obj->getRotationEuler();
            kVec3 before = s_rotBefore;
            kObject *cap = obj;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setRotationForced(kQuat(glm::radians(before))); },
                [cap, after]()
                { cap->setRotationForced(kQuat(glm::radians(after))); }));
        }
        else if (rotPasted)
        {
            kVec3 after = obj->getRotationEuler();
            kVec3 before = eulerPreEdit;
            kObject *cap = obj;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setRotationForced(kQuat(glm::radians(before))); },
                [cap, after]()
                { cap->setRotationForced(kQuat(glm::radians(after))); }));
        }
    }

    // --- Scale ---
    {
        static kVec3 s_scaleBefore;

        kVec3 scl = obj->getScale();
        kVec3 sclPreEdit = scl;
        float s[3] = {scl.x, scl.y, scl.z};

        propLabel(gui, "Scale");
        bool sclPasted = false;
        if (propFieldVec3("##Scl", s, 0.01f, 0.001f, 10000.0f))
        {
            // Use force-setter so the editor can always author the transform.
            obj->setScaleForced(kVec3(s[0], s[1], s[2]));
            mgr->dirtySceneOctrees();
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
            sclPasted = g_propLastPasted;
        }
        if (gui->isItemActivated())
            s_scaleBefore = sclPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            kVec3 after = obj->getScale();
            kVec3 before = s_scaleBefore;
            kObject *cap = obj;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setScaleForced(before); },
                [cap, after]()
                { cap->setScaleForced(after); }));
        }
        else if (sclPasted)
        {
            kVec3 after = obj->getScale();
            kVec3 before = sclPreEdit;
            kObject *cap = obj;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setScaleForced(before); },
                [cap, after]()
                { cap->setScaleForced(after); }));
        }
    }

    propTableEnd(gui);
}

// ---------------------------------------------------------------------------
// Decal section
// ---------------------------------------------------------------------------
static void drawDecalSection(kGuiManager *gui, kDecal *decal, Manager *mgr, bool isDirtyPrefab = false)
{
    if (!sectionHeader(gui, "Decal", isDirtyPrefab))
        return;

    if (!beginPropTable(gui, "DecalTable"))
        return;

    // --- Projection ----------------------------------------------------------
    // The projection volume is derived from the object's transform: the
    // cross-section is the object's local XZ footprint and the volume projects
    // one object-height down the local -Y axis. Rotate/scale the object (in the
    // Transform section above) to reshape the decal projection.
    {
        propLabel(gui, "Projection");
        gui->beginDisabled(true);
        ImGui::TextWrapped("Follows the object's rotation and scale");
        gui->endDisabled();
    }

    // --- Projection layers ---------------------------------------------------
    // Only meshes on the selected layers are projected onto.
    {
        propLabel(gui, "Project Layers");
        uint32_t mask = decal->getProjectionLayerMask();
        kString preview = layerMaskPreview(mgr->layerSettings.layers, mask);
        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##DecalLayers", preview.c_str()))
        {
            for (size_t i = 0; i < mgr->layerSettings.layers.size() && i < 32; ++i)
            {
                bool on = (mask & (1u << i)) != 0u;
                if (propFieldBool(mgr->layerSettings.layers[i].c_str(), &on))
                {
                    if (on) mask |= (1u << i);
                    else    mask &= ~(1u << i);
                    decal->setProjectionLayerMask(mask);
                    mgr->projectSaved = false;
                    mgr->refreshWindowTitle();
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Restrict which object layers this decal projects onto.");
    }

    // --- Rebuild -------------------------------------------------------------
    // Force a projection rebuild (useful after moving the surface a decal is
    // projected onto, which the editor cannot detect automatically).
    {
        propLabel(gui, "Geometry");
        if (ImGui::Button("Rebuild##DecalRebuild", ImVec2(-FLT_MIN, 0.0f)))
            mgr->rebuildDecal(decal);
    }

    // --- Surface offset ------------------------------------------------------
    // How far the generated fragments are pulled back toward the projector so
    // the sticker does not z-fight with the surface it is stamped on.
    {
        propLabel(gui, "Surface Offset");
        float offset = decal->getSurfaceOffset();
        gui->setNextItemWidth(-FLT_MIN);
        if (propFieldFloat("##DecalOffset", &offset, 0.001f, 0.0f, 1.0f, "%.3f"))
        {
            float before = decal->getSurfaceOffset();
            float after = offset;
            decal->setSurfaceOffset(after);
            kDecal *cap = decal;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setSurfaceOffset(before); },
                [cap, after]()
                { cap->setSurfaceOffset(after); }));
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
    }

    // --- Fade by distance ----------------------------------------------------
    // Optionally fades the decal across its projection volume depth: fully
    // opaque at the projector and progressively transparent toward the far
    // face of the volume. Disabled by default.
    {
        propLabel(gui, "Fade By Distance");
        bool fade = decal->getFadeByDistance();
        bool prevFade = fade;
        if (propFieldBool("##DecalFadeByDistance", &fade))
        {
            decal->setFadeByDistance(fade);
            kDecal *cap = decal;
            bool before = prevFade;
            bool after = fade;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setFadeByDistance(before); },
                [cap, after]()
                { cap->setFadeByDistance(after); }));
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Fade the decal out across the projection volume depth (fully transparent at the far face).");
    }

    // --- Material picker -----------------------------------------------------
    // The decal's appearance comes from its material. Pick a .mat whose albedo
    // map carries the decal artwork; an "Unlit" material with alpha blending is
    // recommended so the sticker ignores scene lighting.
    {
        propLabel(gui, "Material");

        std::vector<std::string> matUuids = {""}; // index 0 = "(None)"
        std::vector<std::string> matNames = {"(None)"};
        for (const auto &kv : mgr->fileMap)
        {
            if (kv.second.type == "material")
            {
                matUuids.push_back(kv.first);
                matNames.push_back(fs::path(kv.second.path).stem().string());
            }
        }
        std::vector<const char *> matNamePtrs;
        matNamePtrs.reserve(matNames.size());
        for (auto &n : matNames)
            matNamePtrs.push_back(n.c_str());

        // Current selection comes from the object's stored material UUID.
        std::string assignedUuid = decal->getMaterialUuid();
        int current = 0;
        for (size_t i = 0; i < matUuids.size(); ++i)
            if (matUuids[i] == assignedUuid)
            {
                current = (int)i;
                break;
            }

        auto applyByIndex = [&](int idx)
        {
            if (idx < 0 || idx >= (int)matUuids.size())
                return;
            std::vector<MaterialSnapshot> before = mgr->captureMaterialSubtree(decal);
            bool ok = false;
            if (idx == 0)
            {
                // "(None)" — drop the .mat and rebuild the decal's default
                // built-in material so the decal stays visible. The shader is
                // chosen by the assigned material, so there is no separate
                // shader picker here.
                ok = mgr->applyDecalShaderType(decal, decal->getShaderType());
            }
            else
            {
                auto it = mgr->fileMap.find(matUuids[idx]);
                if (it == mgr->fileMap.end())
                    return;
                fs::path matPath = mgr->projectPath / "Assets" / it->second.path;
                ok = mgr->applyMaterialToObject(decal, matPath, matUuids[idx]);
            }
            if (ok)
            {
                auto cmd = std::make_unique<MaterialCommand>();
                cmd->manager = mgr;
                cmd->before = before;
                cmd->after = mgr->captureMaterialSubtree(decal);
                mgr->undoRedo.push(std::move(cmd));
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
        };

        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##DecalMaterial", &current, matNamePtrs.data(), (int)matNamePtrs.size()))
            applyByIndex(current);

        // Accept a material asset dropped directly onto the combo.
        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload *payload =
                    ImGui::AcceptDragDropPayload("PROJECT_ASSET"))
            {
                std::string dropped((const char *)payload->Data);
                {
                    auto nl = dropped.find('\n');
                    if (nl != std::string::npos)
                        dropped = dropped.substr(0, nl);
                }
                auto it = mgr->fileMap.find(dropped);
                if (it != mgr->fileMap.end() && it->second.type == "material")
                {
                    for (size_t i = 0; i < matUuids.size(); ++i)
                        if (matUuids[i] == dropped)
                        {
                            applyByIndex((int)i);
                            break;
                        }
                }
            }
            ImGui::EndDragDropTarget();
        }
    }

    propTableEnd(gui);

    gui->spacing();
    gui->textDisabled("Renders as a flat quad.");
    gui->textDisabled("Rotate to face the surface, scale to size it.");
    gui->spacing();
}

// ---------------------------------------------------------------------------
// Mesh section
// ---------------------------------------------------------------------------
static void drawMeshSection(kGuiManager *gui, kMesh *mesh, Manager *mgr, PanelTerrain *panelTerrain, bool isDirtyPrefab = false)
{
    // Geometry-less mesh nodes — e.g. the empty root of an imported multi-mesh
    // model, whose geometry lives in its sub-meshes — carry no drawable data, so
    // a File / Material / shadow UI on them is meaningless. Skip the section.
    if (mesh->getVertexCount() <= 0)
        return;

    // Determine if this mesh belongs to a terrain tile.
    // kTerrain objects have type NODE_TYPE_TERRAIN.
    // kMesh-based terrain tiles have serializeType == "terrain".
    bool isTerrain = (mesh->getType() == kNodeType::NODE_TYPE_TERRAIN) ||
                     (mesh->getSerializeType() == "terrain");

    const char *header = isTerrain ? "Terrain" : "Mesh";
    if (!sectionHeader(gui, header, isDirtyPrefab))
        return;

    if (!beginPropTable(gui, "MeshTable"))
        return;

    propLabel(gui, "File");
    gui->beginDisabled(true);
    char fileBuf[256];
    strncpy_s(fileBuf, sizeof(fileBuf), mesh->getFileName().c_str(), _TRUNCATE);
    ImGui::InputText("##MeshFile", fileBuf, sizeof(fileBuf));
    gui->endDisabled();

    // --- Material picker -----------------------------------------------------
    // Lists project .mat assets; selecting one applies it to this mesh (same
    // runtime effect as dragging a material onto the object in the viewport).
    // Also accepts a material dragged onto the field. The assignment is stored
    // as the material asset's UUID on the object, so it persists across save/load.
    if (isTerrain)
    {
        // Terrain tiles own their material: it is created with the tile, persisted
        // next to its height/splat data and deleted with the tile. Only the Terrain
        // panel edits its parameters, so it is not selectable here.
        propLabel(gui, "Material");
        gui->beginDisabled(true);
        ImGui::Button("Owned by the Terrain panel##terrainMat", ImVec2(240, 0));
        gui->endDisabled();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Terrain materials are managed by the Terrain panel.");
    }
    else
    {
        propLabel(gui, "Material");

        std::vector<std::string> matUuids = {""}; // index 0 = "(None)"
        std::vector<std::string> matNames = {"(None)"};
        for (const auto &kv : mgr->fileMap)
        {
            if (kv.second.type == "material")
            {
                matUuids.push_back(kv.first);
                matNames.push_back(fs::path(kv.second.path).stem().string());
            }
        }
        std::vector<const char *> matNamePtrs;
        matNamePtrs.reserve(matNames.size());
        for (auto &n : matNames)
            matNamePtrs.push_back(n.c_str());

        // Current selection comes from the object's stored material UUID.
        std::string assignedUuid = mesh->getMaterialUuid();
        int current = 0;
        for (size_t i = 0; i < matUuids.size(); ++i)
            if (matUuids[i] == assignedUuid)
            {
                current = (int)i;
                break;
            }

        auto applyByIndex = [&](int idx)
        {
            if (idx < 0 || idx >= (int)matUuids.size())
                return;
            // Snapshot the whole subtree so undo restores per-part materials of
            // multi-mesh models, not just the root.
            std::vector<MaterialSnapshot> before = mgr->captureMaterialSubtree(mesh);
            bool ok = false;
            if (idx == 0)
            {
                // "(None)" — revert the object to a fresh default material so its
                // appearance visibly changes back (and clear the stored UUID).
                mgr->applyDefaultMaterialToObject(mesh);
                ok = true;
            }
            else
            {
                auto it = mgr->fileMap.find(matUuids[idx]);
                if (it == mgr->fileMap.end())
                    return;
                fs::path matPath = mgr->projectPath / "Assets" / it->second.path;
                ok = mgr->applyMaterialToObject(mesh, matPath, matUuids[idx]);
            }
            if (ok)
            {
                auto cmd = std::make_unique<MaterialCommand>();
                cmd->manager = mgr;
                cmd->before = before;
                cmd->after = mgr->captureMaterialSubtree(mesh);
                mgr->undoRedo.push(std::move(cmd));
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
        };

        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##MeshMaterial", &current, matNamePtrs.data(), (int)matNamePtrs.size()))
            applyByIndex(current);

        // Accept a material asset dropped directly onto the combo.
        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload *payload =
                    ImGui::AcceptDragDropPayload("PROJECT_ASSET"))
            {
                std::string dropped((const char *)payload->Data);
                {
                    auto nl = dropped.find('\n');
                    if (nl != std::string::npos)
                        dropped = dropped.substr(0, nl);
                }
                auto it = mgr->fileMap.find(dropped);
                if (it != mgr->fileMap.end() && it->second.type == "material")
                {
                    for (size_t i = 0; i < matUuids.size(); ++i)
                        if (matUuids[i] == dropped)
                        {
                            applyByIndex((int)i);
                            break;
                        }
                }
            }
            ImGui::EndDragDropTarget();
        }
    }

    propLabel(gui, "Cast Shadow");
    bool castShadow = mesh->getCastShadow();
    bool prevCastShadow = castShadow;
    if (propFieldBool("##CastShadow", &castShadow))
    {
        mesh->setCastShadow(castShadow);
        kMesh *cap = mesh;
        bool after = castShadow;
        bool before = prevCastShadow;
        mgr->undoRedo.push(std::make_unique<PropertyCommand>(
            [cap, before]()
            { cap->setCastShadow(before); },
            [cap, after]()
            { cap->setCastShadow(after); }));
    }

    propLabel(gui, "Receive Shadow");
    bool receiveShadow = mesh->getReceiveShadow();
    bool prevReceiveShadow = receiveShadow;
    if (propFieldBool("##ReceiveShadow", &receiveShadow))
    {
        mesh->setReceiveShadow(receiveShadow);
        kMesh *cap = mesh;
        bool after = receiveShadow;
        bool before = prevReceiveShadow;
        mgr->undoRedo.push(std::make_unique<PropertyCommand>(
            [cap, before]()
            { cap->setReceiveShadow(before); },
            [cap, after]()
            { cap->setReceiveShadow(after); }));
    }

    propTableEnd(gui);

    // --- Terrain tools (only for terrain meshes) ---
    if (isTerrain && panelTerrain)
    {
        gui->spacing();
        gui->separator();
        gui->spacing();

        auto &sculpt = panelTerrain->sculpt;
        auto &paint = panelTerrain->paint;

        // --- Sculpt toggle button (styled like the Paint Height button) ---
        {
            bool sActive = sculpt.active;
            if (sActive)
            {
                gui->pushStyleColor(ImGuiCol_Button, kVec4(0.44f, 0.67f, 0.39f, 1.0f));
                gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.35f, 0.54f, 0.31f, 1.0f));
            }
            if (gui->button("Sculpt", kIvec2(120, 30)))
            {
                sculpt.active = !sActive;
                if (sculpt.active)
                {
                    paint.active = false;
                    paint.heightActive = false;
                    paint.channel = -1;
                }
            }
            if (sActive)
                gui->popStyleColor(2);

            if (sculpt.active)
            {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f), "Sculpt active");
            }
        }

        // Brush settings (only editable when sculpt is active)
        if (sculpt.active)
        {
            const char *modes[] = {"Raise", "Lower", "Flatten", "Smooth"};
            int currentMode = static_cast<int>(sculpt.mode);
            if (ImGui::Combo("Brush Mode", &currentMode, modes, 4))
            {
                sculpt.mode = static_cast<kTerrain::BrushMode>(currentMode);
                sculpt.affectedTile = nullptr;
            }
            propFieldSliderFloat("Brush Radius", &sculpt.radius, 0.5f, 50.0f, "%.1f");
            propFieldSliderFloat("Brush Strength", &sculpt.strength, 0.01f, 1.0f, "%.2f");
            if (sculpt.mode == kTerrain::BrushMode::Flatten)
                ImGui::Text("Flatten target: %.2f (sampled on first click)", sculpt.flattenHeight);
        }

        gui->spacing();
        gui->separator();
        gui->spacing();

        // --- Splat Mask Paint (R/G/B/A) ---
        gui->text("Mask Paint Channel:");
        const char *chLabels[] = {"R", "G", "B", "A"};

        for (int i = 0; i < 4; ++i)
        {
            bool isActive = (paint.active && paint.channel == i);
            if (isActive)
            {
                switch (i)
                {
                case 0:
                    gui->pushStyleColor(ImGuiCol_Button, kVec4(0.86f, 0.24f, 0.24f, 1.0f));
                    gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.69f, 0.19f, 0.19f, 1.0f));
                    break;
                case 1:
                    gui->pushStyleColor(ImGuiCol_Button, kVec4(0.24f, 0.86f, 0.24f, 1.0f));
                    gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.19f, 0.69f, 0.19f, 1.0f));
                    break;
                case 2:
                    gui->pushStyleColor(ImGuiCol_Button, kVec4(0.24f, 0.24f, 0.86f, 1.0f));
                    gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.19f, 0.19f, 0.69f, 1.0f));
                    break;
                case 3:
                    gui->pushStyleColor(ImGuiCol_Button, kVec4(0.71f, 0.71f, 0.71f, 1.0f));
                    gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.56f, 0.56f, 0.56f, 1.0f));
                    break;
                }
            }

            if (gui->button(chLabels[i], kIvec2(40, 30)))
            {
                if (isActive)
                {
                    paint.active = false;
                    paint.channel = -1;
                }
                else
                {
                    paint.active = true;
                    paint.heightActive = false;
                    sculpt.active = false;
                    paint.channel = i;
                }
            }

            if (isActive)
                gui->popStyleColor(2);

            if (i < 3)
                gui->sameLine();
        }

        if (paint.active && paint.channel >= 0)
        {
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f),
                               "Painting mask on channel %s", chLabels[paint.channel]);
        }

        gui->sameLine();
        // --- Height Paint toggle button ---
        {
            bool hActive = paint.heightActive;
            if (hActive)
            {
                gui->pushStyleColor(ImGuiCol_Button, kVec4(0.44f, 0.67f, 0.39f, 1.0f));
                gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.35f, 0.54f, 0.31f, 1.0f));
            }
            if (gui->button("Paint Height", kIvec2(120, 30)))
            {
                paint.heightActive = !hActive;
                if (paint.heightActive)
                {
                    paint.active = false;
                    paint.channel = -1;
                    sculpt.active = false;
                }
            }
            if (hActive)
                gui->popStyleColor(2);
        }

        if (paint.heightActive)
        {
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f), "Height paint active");
            ImGui::TextDisabled("  Left click = lower (dark)");
            ImGui::TextDisabled("  Right click = raise (light)");
        }

        if (!sculpt.active && !paint.active && !paint.heightActive)
        {
            ImGui::TextDisabled("  Click Sculpt, R/G/B/A mask, or Paint Height");
        }

        gui->spacing();

        // Common paint controls (strength & fade)
        if (propFieldFloat("Strength", &paint.strength, 0.01f, 0.0f, 5.0f, "%.2f"))
            paint.strength = glm::max(0.0f, paint.strength);

        if (propFieldFloat("Fade", &paint.fade, 0.01f, 0.0f, 1.0f, "%.2f"))
            paint.fade = glm::clamp(paint.fade, 0.0f, 1.0f);

        // Mask texture selection (optional)
        gui->text("Paint Mask (optional):");
        static char maskBuf[512] = {0};
        if (paint.maskTexturePath.empty() && maskBuf[0] != 0)
            maskBuf[0] = 0;
        if (!paint.maskTexturePath.empty() && maskBuf[0] == 0)
            strncpy_s(maskBuf, sizeof(maskBuf), paint.maskTexturePath.c_str(), _TRUNCATE);

        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::InputText("##PaintMask", maskBuf, sizeof(maskBuf)))
            paint.maskTexturePath = maskBuf;

        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload *payload =
                    ImGui::AcceptDragDropPayload("PROJECT_ASSET"))
            {
                std::string dropped((const char *)payload->Data);
                {
                    auto nl = dropped.find('\n');
                    if (nl != std::string::npos)
                        dropped = dropped.substr(0, nl);
                }
                auto it = mgr->fileMap.find(dropped);
                if (it != mgr->fileMap.end() && it->second.type == "image")
                {
                    paint.maskTexturePath = it->second.path;
                    strncpy_s(maskBuf, sizeof(maskBuf), it->second.path.c_str(), _TRUNCATE);
                }
            }
            ImGui::EndDragDropTarget();
        }

        // ── Tile Expansion ───────────────────────────────────────────────────
        gui->spacing();
        gui->separator();
        gui->spacing();

        // Find the kTerrain that owns this mesh by scanning the terrain manager.
        kTerrain *ownerTerrain = nullptr;
        if (mgr->terrainManager)
        {
            for (const auto &pair : mgr->terrainManager->getTiles())
            {
                kTerrain *tile = pair.second.get();
                if (tile && tile->getMesh() == mesh)
                {
                    ownerTerrain = tile;
                    break;
                }
            }
        }

        // Helper lambda: expand in a given direction.
        //
        // This must go through PanelTerrain::addTerrainTile() — the single
        // "create a tile" path — instead of creating the tile here. That path
        // fills/mirrors the height field, blends the shared borders into a band
        // so the new tile stitches seamlessly with its neighbours, rebuilds the
        // neighbouring meshes, applies the grid's Position offset and writes the
        // assets the tile owns. Calling createTile() directly left a flat,
        // zero-height tile with a one-sample cliff along every shared edge (and
        // no owned payload, so it also vanished on reload).
        auto expandInDir = [mgr, ownerTerrain](int gx, int gz, const char *dir)
        {
            if (!mgr->terrainManager || !ownerTerrain || !mgr->panelTerrain)
                return;
            int nx = gx, nz = gz;
            if (strcmp(dir, "north") == 0)   nz += 1;
            else if (strcmp(dir, "south") == 0) nz -= 1;
            else if (strcmp(dir, "east") == 0)  nx += 1;
            else if (strcmp(dir, "west") == 0)  nx -= 1;

            if (mgr->terrainManager->getTile(nx, nz))
                return;

            mgr->panelTerrain->addTerrainTile(nx, nz);
        };

        if (ownerTerrain)
        {
            int gx = ownerTerrain->getGridX();
            int gz = ownerTerrain->getGridZ();
            ImGui::Text("Tile (%d, %d)", gx, gz);

            gui->spacing();

            // 2×3 layout:     [+Z] [spacer] [+X]
            //                  [-Z] [spacer] [-X]
            float btnW = 60.0f;

            // Row 1
            if (gui->button("+Z##tn", kIvec2(btnW, 28)))
                expandInDir(gx, gz, "north");
            gui->sameLine();
            gui->text("     ");
            gui->sameLine();
            if (gui->button("+X##te", kIvec2(btnW, 28)))
                expandInDir(gx, gz, "east");

            // Row 2
            if (gui->button("-Z##ts", kIvec2(btnW, 28)))
                expandInDir(gx, gz, "south");
            gui->sameLine();
            gui->text("     ");
            gui->sameLine();
            if (gui->button("-X##tw", kIvec2(btnW, 28)))
                expandInDir(gx, gz, "west");

            gui->spacing();
        }
        else
        {
            gui->textDisabled("Expand: (tile not found in manager)");
        }
    }
}

// ---------------------------------------------------------------------------
// Camera section
// ---------------------------------------------------------------------------
static void drawCameraSection(kGuiManager *gui, kCamera *cam, Manager *mgr, bool isDirtyPrefab = false)
{
    if (!sectionHeader(gui, "Camera", isDirtyPrefab))
        return;

    if (!beginPropTable(gui, "CamTable"))
        return;

    // FOV
    {
        static float s_fovBefore = 0.0f;
        float fov = cam->getFOV();
        float fovPreEdit = fov;
        propLabel(gui, "FOV");
        if (propFieldFloat("##FOV", &fov, 0.5f, 1.0f, 179.0f, "%.1f deg"))
            cam->setFOV(fov);
        if (gui->isItemActivated())
            s_fovBefore = fovPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = cam->getFOV();
            float before = s_fovBefore;
            kCamera *cap = cam;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setFOV(before); },
                [cap, after]()
                { cap->setFOV(after); }));
        }
    }

    // Near Clip
    {
        static float s_nearBefore = 0.0f;
        float nearClip = cam->getNearClip();
        float nearPreEdit = nearClip;
        propLabel(gui, "Near Clip");
        if (propFieldFloat("##Near", &nearClip, 0.01f, 0.001f, 10000.0f, "%.3f"))
            cam->setNearClip(nearClip);
        if (gui->isItemActivated())
            s_nearBefore = nearPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = cam->getNearClip();
            float before = s_nearBefore;
            kCamera *cap = cam;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setNearClip(before); },
                [cap, after]()
                { cap->setNearClip(after); }));
        }
    }

    // Far Clip
    {
        static float s_farBefore = 0.0f;
        float farClip = cam->getFarClip();
        float farPreEdit = farClip;
        propLabel(gui, "Far Clip");
        if (propFieldFloat("##Far", &farClip, 1.0f, 0.1f, 100000.0f, "%.1f"))
            cam->setFarClip(farClip);
        if (gui->isItemActivated())
            s_farBefore = farPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = cam->getFarClip();
            float before = s_farBefore;
            kCamera *cap = cam;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setFarClip(before); },
                [cap, after]()
                { cap->setFarClip(after); }));
        }
    }

    // Scene selector
    {
        kWorld *world = mgr->getWorld();
        const auto &scenes = world ? world->getScenes() : std::vector<kScene *>{};

        std::vector<kScene *> gameScenes;
        for (size_t i = 1; i < scenes.size(); ++i)
            gameScenes.push_back(scenes[i]);

        std::vector<std::string> sceneNames;
        sceneNames.push_back("(Auto)");
        for (kScene *s : gameScenes)
            sceneNames.push_back(s->getName().empty() ? "(unnamed)" : s->getName());

        int curIdx = 0;
        for (int i = 0; i < (int)gameScenes.size(); ++i)
            if (gameScenes[i]->getUuid() == cam->getSceneUuid())
            {
                curIdx = i + 1;
                break;
            }

        std::vector<const char *> scenePtrs;
        for (auto &s : sceneNames)
            scenePtrs.push_back(s.c_str());

        propLabel(gui, "Scene");
        if (ImGui::Combo("##CamScene", &curIdx, scenePtrs.data(), (int)scenePtrs.size()))
            cam->setSceneUuid(curIdx == 0 ? "" : gameScenes[curIdx - 1]->getUuid());
    }

    // Planar reflection — real-time mirror view captured by a hidden camera.
    {
        propLabel(gui, "Planar Reflection");
        bool planar = cam->getPlanarReflection();
        if (propFieldBool("##CamPlanarReflection", &planar))
            cam->setPlanarReflection(planar);
        if (cam->getPlanarReflection())
        {
            propLabel(gui, "Reflect Static Objects");
            bool reflectStatic = cam->getPlanarReflectStatic();
            if (propFieldBool("##CamPlanarStatic", &reflectStatic))
                cam->setPlanarReflectStatic(reflectStatic);
            if (gui->isItemHovered())
                gui->setItemTooltip("Include static meshes in the mirror view. Leave checked to see the static scene reflected.");

            propLabel(gui, "Reflect Dynamic Objects");
            bool reflectDynamic = cam->getPlanarReflectDynamic();
            if (propFieldBool("##CamPlanarDynamic", &reflectDynamic))
                cam->setPlanarReflectDynamic(reflectDynamic);

            const kVec3 dirV = cam->getPlanarReflectorDirection();
            float dir[3] = {dirV.x, dirV.y, dirV.z};
            propLabel(gui, "Reflector Direction");
            if (propFieldVec3("##CamPlanarDir", dir, 0.05f, -1.0f, 1.0f, "%.2f"))
                cam->setPlanarReflectorDirection(kVec3(dir[0], dir[1], dir[2]));
            if (gui->isItemHovered())
                gui->setItemTooltip("Reflective plane normal pointing toward the camera (world space). Floor below: (0,1,0). Wall in front: (0,0,1) when looking along -Z. The plane sits 'Distance' units from the camera opposite the normal.");

            float dist = cam->getPlanarReflectorDistance();
            propLabel(gui, "Reflector Distance");
            if (propFieldFloat("##CamPlanarDistance", &dist, 0.05f, -10000.0f, 10000.0f, "%.3f"))
                cam->setPlanarReflectorDistance(dist);
            if (gui->isItemHovered())
                gui->setItemTooltip("Signed distance from the camera to the reflective plane along the reflector direction.");

            float clip = cam->getPlanarClip();
            propLabel(gui, "Plane Clip");
            if (propFieldFloat("##CamPlanarClip", &clip, 0.005f, 0.0f, 100.0f, "%.3f"))
                cam->setPlanarClip(clip);
            if (gui->isItemHovered())
                gui->setItemTooltip("Geometry within this distance of the plane is clipped out of the mirror view, and marks the surface band that receives the planar reflection.");
        }
    }

    // Screen-space effects — applied only when this camera renders the Game view.
    {
        kCamera::kScreenEffects fx = cam->getScreenEffects();
        bool changed = false;

        propLabel(gui, "HDR");
        changed |= propFieldBool("##CamHDR", &fx.hdr);
        if (fx.hdr)
        {
            propLabel(gui, "Auto Exposure");
            changed |= propFieldBool("##CamAutoExposure", &fx.autoExposure);
            if (fx.autoExposure)
            {
                propLabel(gui, "AE Key");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamAEKey", &fx.autoExposureKey, 0.05f, 1.0f, "%.2f");
                propLabel(gui, "AE Min");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamAEMin", &fx.autoExposureMin, 0.05f, 4.0f, "%.2f");
                propLabel(gui, "AE Max");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamAEMax", &fx.autoExposureMax, 0.5f, 20.0f, "%.2f");
                propLabel(gui, "AE Speed");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamAESpeed", &fx.autoExposureSpeed, 0.1f, 10.0f, "%.2f");
            }
            else
            {
                propLabel(gui, "Exposure");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamExposure", &fx.exposure, 0.2f, 4.0f, "%.2f");
            }
        }

        propLabel(gui, "SSAO");
        changed |= propFieldBool("##CamSSAO", &fx.ssao);
        if (fx.ssao)
        {
            propLabel(gui, "AO Radius");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSAORadius", &fx.ssaoRadius, 0.1f, 3.0f, "%.2f");
            propLabel(gui, "AO Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSAOStrength", &fx.ssaoIntensity, 0.1f, 4.0f, "%.2f");
            propLabel(gui, "AO Resolution");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSAORes", &fx.ssaoResolution, 0.25f, 2.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("AO buffer resolution relative to the screen (1 = native, 2 = supersampled).");
            propLabel(gui, "AO Blur");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSAOBlur", &fx.ssaoBlur, 0, 3);
            if (gui->isItemHovered())
                gui->setItemTooltip("Depth-aware bilateral blur radius on the AO buffer in texels (0 = off, 1 = 3x3, 2 = 5x5, 3 = 7x7).");
        }

        propLabel(gui, "SSR");
        changed |= propFieldBool("##CamSSR", &fx.ssr);
        if (fx.ssr)
        {
            propLabel(gui, "SSR Distance");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSRDist", &fx.ssrMaxDistance, 1.0f, 80.0f, "%.0f");
            propLabel(gui, "SSR Steps");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSRSteps", &fx.ssrSteps, 4, 64);
            propLabel(gui, "SSR Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSRIntensity", &fx.ssrIntensity, 0.02f, 1.0f, "%.2f");
            propLabel(gui, "SSR Resolution");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSRRes", &fx.ssrResolution, 0.25f, 2.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("SSR buffer resolution relative to the screen (1 = native, 2 = supersampled).");
            propLabel(gui, "SSR Blur");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSRBlur", &fx.ssrBlur, 0, 3);
            if (gui->isItemHovered())
                gui->setItemTooltip("Depth-aware bilateral blur radius on the SSR buffer in texels (0 = off, 1 = 3x3, 2 = 5x5, 3 = 7x7).");
            propLabel(gui, "SSR Thickness");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSRThickness", &fx.ssrThickness, 0.05f, 8.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Max view-space depth gap accepted as an SSR hit. Larger catches thicker occluders; smaller avoids halos.");
            propLabel(gui, "SSR Edge Fade");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSREdgeFade", &fx.ssrEdgeFade, 0.0f, 0.25f, "%.3f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Fade SSR out near the screen border to hide rays that leave the view. 0 = off.");
            propLabel(gui, "SSR Planar Reflection");
            changed |= propFieldBool("##CamSSRPlanar", &fx.ssrPlanarReflection);
            if (gui->isItemHovered())
                gui->setItemTooltip("Use the camera's reflector direction/distance to produce a pseudo planar reflection in the SSR pass.");
        }

        propLabel(gui, "SSGI");
        changed |= propFieldBool("##CamSSGI", &fx.ssgi);
        if (fx.ssgi)
        {
            propLabel(gui, "GI Radius");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSGIRadius", &fx.ssgiRadius, 0.5f, 6.0f, "%.2f");
            propLabel(gui, "GI Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSGIStrength", &fx.ssgiIntensity, 0.1f, 3.0f, "%.2f");
            propLabel(gui, "GI Resolution");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSGIRes", &fx.ssgiResolution, 0.25f, 2.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("SSGI buffer resolution relative to the screen (1 = native, 2 = supersampled).");
            propLabel(gui, "GI Rays");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSGIRays", &fx.ssgiRays, 8, 64);
            if (gui->isItemHovered())
                gui->setItemTooltip("Hemisphere rays per pixel; more rays reduce noise.");
            propLabel(gui, "GI Steps");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSGISteps", &fx.ssgiSteps, 4, 16);
            propLabel(gui, "GI Blur");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSGIBlur", &fx.ssgiBlur, 0, 3);
            if (gui->isItemHovered())
                gui->setItemTooltip("Box-blur radius on the SSGI buffer in texels (0 = off, 1 = 3x3, 2 = 5x5, 3 = 7x7).");
        }

        propLabel(gui, "Contact Shadows");
        changed |= propFieldBool("##CamContactShadows", &fx.contactShadows);
        if (fx.contactShadows)
        {
            propLabel(gui, "Contact Distance");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamContactDistance", &fx.contactShadowDistance, 0.05f, 2.0f, "%.2f");
            propLabel(gui, "Contact Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamContactStrength", &fx.contactShadowIntensity, 0.0f, 1.0f, "%.2f");
            propLabel(gui, "Contact Thickness");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamContactThickness", &fx.contactShadowThickness, 0.02f, 1.0f, "%.2f");
            propLabel(gui, "Contact Steps");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamContactSteps", &fx.contactShadowSteps, 4, 32);
            if (gui->isItemHovered())
                gui->setItemTooltip("Depth ray-march steps towards the primary directional light.");
        }

        propLabel(gui, "Bloom");
        changed |= propFieldBool("##CamBloom", &fx.bloom);
        if (fx.bloom)
        {
            propLabel(gui, "Bloom Threshold");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamBloomThreshold", &fx.bloomThreshold, 0.0f, 4.0f, "%.2f");
            propLabel(gui, "Bloom Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamBloomStrength", &fx.bloomIntensity, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Bloom Radius");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamBloomRadius", &fx.bloomRadius, 0.5f, 6.0f, "%.2f");
            propLabel(gui, "Bloom Resolution");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamBloomRes", &fx.bloomResolution, 0.25f, 1.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Bloom target resolution relative to the screen.");
        }

        propLabel(gui, "Lens Flare");
        changed |= propFieldBool("##CamLensFlare", &fx.lensFlare);
        if (fx.lensFlare)
        {
            propLabel(gui, "Flare Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFlareStrength", &fx.lensFlareIntensity, 0.0f, 2.0f, "%.2f");
            propLabel(gui, "Flare Ghosts");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamFlareGhosts", &fx.lensFlareGhosts, 1, 8);
            propLabel(gui, "Flare Spread");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFlareSpread", &fx.lensFlareSpread, 0.2f, 3.0f, "%.2f");
            propLabel(gui, "Bright Threshold");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFlareThreshold", &fx.bloomThreshold, 0.0f, 4.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Brightness above which pixels feed bloom, lens flare and lens dirt. Shared with Bloom.");
        }

        propLabel(gui, "Lens Dirt");
        changed |= propFieldBool("##CamLensDirt", &fx.lensDirt);
        if (fx.lensDirt)
        {
            propLabel(gui, "Dirt Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDirtStrength", &fx.lensDirtIntensity, 0.0f, 2.0f, "%.2f");
            propLabel(gui, "Dirt Scale");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDirtScale", &fx.lensDirtScale, 0.2f, 3.0f, "%.2f");
            propLabel(gui, "Bright Threshold");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDirtThreshold", &fx.bloomThreshold, 0.0f, 4.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Procedural dirt modulated by light above this threshold. Shared with Bloom.");
        }

        propLabel(gui, "Water Drops / Rain");
        changed |= propFieldBool("##CamWaterDrops", &fx.waterDrops);
        if (fx.waterDrops)
        {
            propLabel(gui, "Drop Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDropStrength", &fx.waterDropIntensity, 0.0f, 2.0f, "%.2f");
            propLabel(gui, "Drop Density");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDropDensity", &fx.waterDropDensity, 0.0f, 1.5f, "%.2f");
            propLabel(gui, "Drop Speed");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDropSpeed", &fx.waterDropSpeed, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Rain");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamRain", &fx.waterRain, 0.0f, 1.5f, "%.2f");
        }

        propLabel(gui, "Depth of Field");
        changed |= propFieldBool("##CamDoF", &fx.depthOfField);
        if (fx.depthOfField)
        {
            propLabel(gui, "Focus Distance");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDoFFocus", &fx.dofFocusDistance, 0.5f, 60.0f, "%.2f");
            propLabel(gui, "Focus Range");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDoFRange", &fx.dofFocusRange, 0.1f, 30.0f, "%.2f");
            propLabel(gui, "Blur Radius");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamDoFBlur", &fx.dofIntensity, 0.0f, 40.0f, "%.1f px");
            propLabel(gui, "Samples");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamDoFSamples", &fx.dofSamples, 4, 32);
        }

        propLabel(gui, "Motion Blur (Vector)");
        changed |= propFieldBool("##CamMotionBlur", &fx.motionBlur);
        if (fx.motionBlur)
        {
            propLabel(gui, "Blur Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamMotionStrength", &fx.motionBlurStrength, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Samples");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamMotionSamples", &fx.motionBlurSamples, 2, 16);
            if (gui->isItemHovered())
                gui->setItemTooltip("Camera-motion vectors are reprojected from the previous frame.");
        }

        propLabel(gui, "Fog Scattering");
        changed |= propFieldBool("##CamFogScattering", &fx.fogScattering);
        if (fx.fogScattering)
        {
            propLabel(gui, "Fog Density");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFogDensity", &fx.fogDensity, 0.0001f, 0.2f, "%.4f");
            propLabel(gui, "Fog Start");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFogStart", &fx.fogStart, 0.0f, 100.0f, "%.1f");
            propLabel(gui, "Fog Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFogStrength", &fx.fogIntensity, 0.0f, 2.0f, "%.2f");
            propLabel(gui, "Anisotropy");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFogAnisotropy", &fx.fogAnisotropy, -0.9f, 0.9f, "%.2f");
            propLabel(gui, "Sun Scatter");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFogSun", &fx.fogSunStrength, 0.0f, 3.0f, "%.2f");
            {
                float fogCol[3] = {fx.fogColorR, fx.fogColorG, fx.fogColorB};
                propLabel(gui, "Fog Color");
                if (propFieldColor3("##CamFogColor", fogCol))
                {
                    fx.fogColorR = fogCol[0];
                    fx.fogColorG = fogCol[1];
                    fx.fogColorB = fogCol[2];
                    changed = true;
                }
            }
            propLabel(gui, "Volumetric Fog");
            changed |= propFieldBool("##CamFogVolumetric", &fx.fogVolumetric);
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Ray-marched fog with 3D noise, height falloff, and light "
                    "shafts from the shadow-casting spot/point lights.");
            if (fx.fogVolumetric)
            {
                propLabel(gui, "March Steps");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderInt("##CamFogSteps", &fx.fogSteps, 8, 128);
                propLabel(gui, "Max Distance");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamFogMaxDist", &fx.fogMaxDistance, 5.0f, 500.0f, "%.0f");
                propLabel(gui, "Noise Strength");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamFogNoiseStrength", &fx.fogNoiseStrength, 0.0f, 1.0f, "%.2f");
                propLabel(gui, "Noise Scale");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamFogNoiseScale", &fx.fogNoiseScale, 0.005f, 1.0f, "%.3f");
                propLabel(gui, "Noise Speed");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamFogNoiseSpeed", &fx.fogNoiseSpeed, 0.0f, 1.0f, "%.2f");
                propLabel(gui, "Height Falloff");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamFogHeight", &fx.fogHeightFalloff, 0.0f, 0.5f, "%.3f");
                propLabel(gui, "Light Shafts");
                gui->setNextItemWidth(150.0f);
                changed |= propFieldSliderFloat("##CamFogLight", &fx.fogLightStrength, 0.0f, 5.0f, "%.2f");
            }
        }

        propLabel(gui, "Refraction");
        changed |= propFieldBool("##CamRefraction", &fx.refraction);
        if (fx.refraction)
        {
            propLabel(gui, "Refraction Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamRefractionStrength", &fx.refractionStrength, 0.0f, 2.0f, "%.2f");
            propLabel(gui, "Ripple Scale");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamRefractionScale", &fx.refractionScale, 1.0f, 20.0f, "%.1f");
            propLabel(gui, "Ripple Speed");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamRefractionSpeed", &fx.refractionSpeed, 0.0f, 3.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Screen-space refraction: animated procedural ripple distortion.");
        }

        propLabel(gui, "Subsurface Scattering");
        changed |= propFieldBool("##CamSubsurface", &fx.subsurface);
        if (fx.subsurface)
        {
            propLabel(gui, "Scatter Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSSStrength", &fx.sssStrength, 0.0f, 2.0f, "%.2f");
            propLabel(gui, "Scatter Radius");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamSSSRadius", &fx.sssRadius, 0.0f, 32.0f, "%.1f px");
            propLabel(gui, "Scatter Samples");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamSSSSamples", &fx.sssSamples, 4, 24);
            {
                float sssCol[3] = {fx.sssColorR, fx.sssColorG, fx.sssColorB};
                propLabel(gui, "Scatter Color");
                if (propFieldColor3("##CamSSSColor", sssCol))
                {
                    fx.sssColorR = sssCol[0];
                    fx.sssColorG = sssCol[1];
                    fx.sssColorB = sssCol[2];
                    changed = true;
                }
            }
            if (gui->isItemHovered())
                gui->setItemTooltip("Depth-aware screen-space diffusion; approximates warm subsurface bleed.");
        }

        propLabel(gui, "Vignette");
        changed |= propFieldBool("##CamVignette", &fx.vignette);
        if (fx.vignette)
        {
            propLabel(gui, "Vignette Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamVignetteStrength", &fx.vignetteStrength, 0.0f, 1.0f, "%.2f");
            propLabel(gui, "Vignette Radius");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamVignetteRadius", &fx.vignetteRadius, 0.0f, 1.5f, "%.2f");
            propLabel(gui, "Vignette Softness");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamVignetteSoftness", &fx.vignetteSoftness, 0.01f, 1.0f, "%.2f");
        }

        propLabel(gui, "Fisheye");
        changed |= propFieldBool("##CamFisheye", &fx.fisheye);
        if (fx.fisheye)
        {
            propLabel(gui, "Fisheye Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamFisheyeStrength", &fx.fisheyeStrength, 0.0f, 2.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Barrel/fisheye lens distortion; corners are preserved.");
        }

        propLabel(gui, "FXAA");
        changed |= propFieldBool("##CamFXAA", &fx.fxaa);
        if (gui->isItemHovered())
            gui->setItemTooltip("Final-pass FXAA edge smoothing. Does not require camera motion.");

        propLabel(gui, "TAA");
        changed |= propFieldBool("##CamTAA", &fx.taa);
        if (gui->isItemHovered())
            gui->setItemTooltip("Temporal AA: sub-pixel camera jitter plus reprojected history. Can ghost on fast motion or camera cuts.");
        if (fx.taa)
        {
            propLabel(gui, "TAA Blend");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamTAABlend", &fx.taaBlend, 0.0f, 0.95f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("History weight. Higher is smoother but ghosts more; lower is more responsive.");
        }

        propLabel(gui, "Chromatic Aberration");
        changed |= propFieldBool("##CamChromaticAberration", &fx.chromaticAberration);
        if (fx.chromaticAberration)
        {
            propLabel(gui, "CA Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamCAStrength", &fx.chromaticAberrationIntensity, 0.0f, 2.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Radial RGB channel separation; strongest toward the frame edges.");
        }

        propLabel(gui, "Film Grain");
        changed |= propFieldBool("##CamFilmGrain", &fx.filmGrain);
        if (fx.filmGrain)
        {
            propLabel(gui, "Grain Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGrainStrength", &fx.filmGrainIntensity, 0.0f, 1.0f, "%.2f");
            propLabel(gui, "Grain Size");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGrainSize", &fx.filmGrainSize, 0.25f, 4.0f, "%.2f");
            propLabel(gui, "Grain Speed");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGrainSpeed", &fx.filmGrainSpeed, 0.0f, 4.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Animated monochrome film grain, applied after anti-aliasing.");
        }

        propLabel(gui, "God Rays");
        changed |= propFieldBool("##CamGodRays", &fx.godRays);
        if (fx.godRays)
        {
            propLabel(gui, "Ray Strength");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGodRayStrength", &fx.godRayIntensity, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Bright Threshold");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGodRayThreshold", &fx.godRayThreshold, 0.0f, 4.0f, "%.2f");
            propLabel(gui, "Decay");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGodRayDecay", &fx.godRayDecay, 0.5f, 1.0f, "%.2f");
            propLabel(gui, "Samples");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderInt("##CamGodRaySamples", &fx.godRaySamples, 8, 64);
            propLabel(gui, "Ray Resolution");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamGodRayResolution", &fx.godRayResolution, 0.25f, 1.0f, "%.2f");
            if (gui->isItemHovered())
                gui->setItemTooltip("Screen-space radial light shafts toward the primary directional light; the sun must be visible in the Game view.");
        }

        propLabel(gui, "Tone Mapping");
        changed |= propFieldBool("##CamToneMap", &fx.toneMap);
        if (fx.toneMap)
        {
            float color[3] = {fx.toneMapColorR, fx.toneMapColorG, fx.toneMapColorB};
            propLabel(gui, "Color");
            if (propFieldColor3("##CamToneColor", color))
            {
                fx.toneMapColorR = color[0];
                fx.toneMapColorG = color[1];
                fx.toneMapColorB = color[2];
                changed = true;
            }
            propLabel(gui, "Brightness");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneBrightness", &fx.toneMapBrightness, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Contrast");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneContrast", &fx.toneMapContrast, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Saturation");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneSaturation", &fx.toneMapSaturation, 0.0f, 3.0f, "%.2f");
            propLabel(gui, "Hue");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneHue", &fx.toneMapHue, -180.0f, 180.0f, "%.0f deg");
            propLabel(gui, "Gamma");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneGamma", &fx.toneMapGamma, 0.2f, 3.0f, "%.2f");
            propLabel(gui, "Level Black");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneBlack", &fx.toneMapBlack, 0.0f, 1.0f, "%.2f");
            propLabel(gui, "Level White");
            gui->setNextItemWidth(150.0f);
            changed |= propFieldSliderFloat("##CamToneWhite", &fx.toneMapWhite, 0.0f, 1.0f, "%.2f");
        }

        if (changed)
        {
            cam->setScreenEffects(fx);
            mgr->projectSaved = false;
        }
    }

    propTableEnd(gui);

    // Set / unset this camera as the default for the Game panel
    gui->spacing();
    bool isDefault = (mgr->defaultGameCamera == cam);
    if (isDefault)
    {
        gui->pushStyleColor(ImGuiCol_Button, kVec4(0.26f, 0.59f, 0.98f, 1.00f));
        gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.26f, 0.59f, 0.98f, 0.85f));
    }
    if (gui->button(isDefault ? "Default Camera" : "Set as Default", kIvec2(-1, 0)))
        mgr->defaultGameCamera = isDefault ? nullptr : cam;
    if (isDefault)
        gui->popStyleColor(2);
    if (gui->isItemHovered())
        gui->setItemTooltip(isDefault
                                ? "This is the active Game panel camera.\nClick to unset."
                                : "Use this camera as the default in the Game panel.");
}

// ---------------------------------------------------------------------------
// Light section
// ---------------------------------------------------------------------------
static void drawLightSection(kGuiManager *gui, kLight *light, Manager *mgr, bool isDirtyPrefab = false)
{
    kLightType lt = light->getLightType();

    const char *header = "Light";
    if (lt == LIGHT_TYPE_SUN)
        header = "Light (Sun)";
    else if (lt == LIGHT_TYPE_POINT)
        header = "Light (Point)";
    else if (lt == LIGHT_TYPE_SPOT)
        header = "Light (Spot)";

    if (!sectionHeader(gui, header, isDirtyPrefab))
        return;

    if (!beginPropTable(gui, "LightTable"))
        return;

    // Power
    {
        static float s_pwrBefore = 0.0f;
        float pwr = light->getPower();
        float pwrPreEdit = pwr;
        propLabel(gui, "Power");
        if (propFieldFloat("##Power", &pwr, 0.1f, 0.0f, 10000.0f))
            light->setPower(pwr);
        if (gui->isItemHovered())
            gui->setItemTooltip(
                "Brightness multiplier. Scales the light's intensity only, not its "
                "size or falloff distance.");
        if (gui->isItemActivated())
            s_pwrBefore = pwrPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = light->getPower();
            float before = s_pwrBefore;
            kLight *cap = light;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setPower(before); },
                [cap, after]()
                { cap->setPower(after); }));
        }
    }

    // Diffuse
    {
        static kVec3 s_diffBefore;
        kVec3 diff = light->getDiffuseColor();
        kVec3 diffPreEdit = diff;
        float diffF[3] = {diff.r, diff.g, diff.b};
        propLabel(gui, "Diffuse");
        if (propFieldColor3("##Diffuse", diffF))
            light->setDiffuseColor(kVec3(diffF[0], diffF[1], diffF[2]));
        if (gui->isItemActivated())
            s_diffBefore = diffPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            kVec3 after = light->getDiffuseColor();
            kVec3 before = s_diffBefore;
            kLight *cap = light;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setDiffuseColor(before); },
                [cap, after]()
                { cap->setDiffuseColor(after); }));
        }
    }

    // Specular
    {
        static kVec3 s_specBefore;
        kVec3 spec = light->getSpecularColor();
        kVec3 specPreEdit = spec;
        float specF[3] = {spec.r, spec.g, spec.b};
        propLabel(gui, "Specular");
        if (propFieldColor3("##Specular", specF))
            light->setSpecularColor(kVec3(specF[0], specF[1], specF[2]));
        if (gui->isItemActivated())
            s_specBefore = specPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            kVec3 after = light->getSpecularColor();
            kVec3 before = s_specBefore;
            kLight *cap = light;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setSpecularColor(before); },
                [cap, after]()
                { cap->setSpecularColor(after); }));
        }
    }

    if (lt == LIGHT_TYPE_POINT || lt == LIGHT_TYPE_SPOT)
    {
        // Constant
        {
            static float s_constBefore = 0.0f;
            float c = light->getConstant();
            float cPreEdit = c;
            propLabel(gui, "Constant");
            if (propFieldFloat("##Constant", &c, 0.01f, 0.0f, 10.0f))
                light->setConstant(c);
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Falloff constant. Brightness is divided by "
                    "(Constant + Linear*d + Quadratic*d*d); higher values make the "
                    "light fade faster and shrink its reach. Power controls brightness.");
            if (gui->isItemActivated())
                s_constBefore = cPreEdit;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getConstant();
                float before = s_constBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]()
                    { cap->setConstant(before); },
                    [cap, after]()
                    { cap->setConstant(after); }));
            }
        }
        // Linear
        {
            static float s_linBefore = 0.0f;
            float l = light->getLinear();
            float lPreEdit = l;
            propLabel(gui, "Linear");
            if (propFieldFloat("##Linear", &l, 0.01f, 0.0f, 10.0f))
                light->setLinear(l);
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Falloff linear term. Higher values make brightness fade faster "
                    "with distance.");
            if (gui->isItemActivated())
                s_linBefore = lPreEdit;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getLinear();
                float before = s_linBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]()
                    { cap->setLinear(before); },
                    [cap, after]()
                    { cap->setLinear(after); }));
            }
        }
        // Quadratic
        {
            static float s_quadBefore = 0.0f;
            float q = light->getQuadratic();
            float qPreEdit = q;
            propLabel(gui, "Quadratic");
            if (propFieldFloat("##Quadratic", &q, 0.01f, 0.0f, 10.0f))
                light->setQuadratic(q);
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Falloff quadratic term. Higher values make the light fall off "
                    "more sharply with distance (inverse-square-like).");
            if (gui->isItemActivated())
                s_quadBefore = qPreEdit;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getQuadratic();
                float before = s_quadBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]()
                    { cap->setQuadratic(before); },
                    [cap, after]()
                    { cap->setQuadratic(after); }));
            }
        }
    }

    if (lt == LIGHT_TYPE_SPOT)
    {
        // Inner cone
        {
            static float s_innerBefore = 0.0f;
            float inner = glm::degrees(glm::acos(light->getCutOff()));
            float innerPreEdit = inner;
            propLabel(gui, "Inner Cone");
            if (propFieldFloat("##InnerCone", &inner, 0.5f, 0.0f, 89.0f, "%.1f deg"))
                light->setCutOff(glm::cos(glm::radians(inner)));
            if (gui->isItemActivated())
                s_innerBefore = innerPreEdit;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = glm::degrees(glm::acos(light->getCutOff()));
                float before = s_innerBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]()
                    { cap->setCutOff(glm::cos(glm::radians(before))); },
                    [cap, after]()
                    { cap->setCutOff(glm::cos(glm::radians(after))); }));
            }
        }
        // Outer cone
        {
            static float s_outerBefore = 0.0f;
            float outer = glm::degrees(glm::acos(light->getOuterCutOff()));
            float outerPreEdit = outer;
            propLabel(gui, "Outer Cone");
            if (propFieldFloat("##OuterCone", &outer, 0.5f, 0.0f, 89.0f, "%.1f deg"))
                light->setOuterCutOff(glm::cos(glm::radians(outer)));
            if (gui->isItemActivated())
                s_outerBefore = outerPreEdit;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = glm::degrees(glm::acos(light->getOuterCutOff()));
                float before = s_outerBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]()
                    { cap->setOuterCutOff(glm::cos(glm::radians(before))); },
                    [cap, after]()
                    { cap->setOuterCutOff(glm::cos(glm::radians(after))); }));
            }
        }
        // Distance (maximum reach, 0 = unlimited)
        {
            static float s_distBefore = 0.0f;
            float dist = light->getDistance();
            float distPreEdit = dist;
            propLabel(gui, "Distance");
            if (propFieldFloat("##SpotDistance", &dist, 0.1f, 0.0f, 1000.0f, "%.2f"))
                light->setDistance(std::max(0.0f, dist));
            if (gui->isItemHovered())
                gui->setItemTooltip("Maximum reach of the spotlight in world units (0 = unlimited).");
            if (gui->isItemActivated())
                s_distBefore = distPreEdit;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getDistance();
                float before = s_distBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]()
                    { cap->setDistance(before); },
                    [cap, after]()
                    { cap->setDistance(after); }));
            }
        }
    }

    // ------------------------------------------------------------------
    // Real-time drop shadows. Sun lights use the cascaded shadow map; the
    // first active shadow-casting spot and point light each get their own
    // depth map (point lights use a 6-face cube rendered into a depth array).
    // ------------------------------------------------------------------
    {
        const bool shadowsBefore = light->getCastShadows();
        bool shadowsOn = shadowsBefore;
        propLabel(gui, "Cast Shadows");
        if (propFieldBool("##LightCastShadows", &shadowsOn))
        {
            light->setCastShadows(shadowsOn);
            kLight *cap = light;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, shadowsBefore]() { cap->setCastShadows(shadowsBefore); },
                [cap, shadowsOn]() { cap->setCastShadows(shadowsOn); }));
        }
        if (gui->isItemHovered())
            gui->setItemTooltip(
                "Cast real-time drop shadows. Sun lights use the cascaded "
                "shadow map; the first shadow-casting spot and point light get "
                "local shadow maps.");

        if (lt == LIGHT_TYPE_POINT || lt == LIGHT_TYPE_SPOT)
        {
            static float s_shadowDistBefore = 0.0f;
            float sd = light->getShadowDistance();
            const float sdPre = sd;
            propLabel(gui, "Shadow Distance");
            if (propFieldFloat("##LightShadowDistance", &sd, 0.1f, 0.0f, 10000.0f, "%.2f"))
                light->setShadowDistance(std::max(0.0f, sd));
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Far plane of this light's shadow map in world units. "
                    "0 = automatic: a spot uses its Distance when set (otherwise "
                    "50), a point light uses 50.");
            if (gui->isItemActivated())
                s_shadowDistBefore = sdPre;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getShadowDistance();
                float before = s_shadowDistBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]() { cap->setShadowDistance(before); },
                    [cap, after]() { cap->setShadowDistance(after); }));
            }
        }
    }

    // ------------------------------------------------------------------
    // Projected light texture (cookie / gobo) — available for every light
    // type. Shadow mode uses the texture luminance as a fake shadow mask;
    // Colored mode tints the light with the texture RGB (stained glass).
    // ------------------------------------------------------------------
    {
        // Image assets, sorted by name. GUI/sprite images are not useful as
        // light cookies, so skip them like the material texture picker does.
        struct LightTexAsset
        {
            std::string name;
            std::string uuid;
        };
        std::vector<LightTexAsset> texAssets;
        for (const auto &kv : mgr->fileMap)
        {
            if (kv.second.type != "image")
                continue;
            int imgType = 0;
            fs::path mp = mgr->projectPath / "Library" / "Metadata" / (kv.first + ".json");
            try
            {
                std::ifstream mf(mp);
                if (mf)
                {
                    nlohmann::json mj;
                    mf >> mj;
                    imgType = mj.value("imageType", 0);
                }
            }
            catch (...)
            {
            }
            if (imgType == 1 || imgType == 2)
                continue;
            texAssets.push_back({fs::path(kv.second.path).stem().string(), kv.first});
        }
        std::sort(texAssets.begin(), texAssets.end(),
                  [](const LightTexAsset &a, const LightTexAsset &b)
                  {
                      return std::lexicographical_compare(
                          a.name.begin(), a.name.end(), b.name.begin(), b.name.end(),
                          [](unsigned char c1, unsigned char c2)
                          { return std::tolower(c1) < std::tolower(c2); });
                  });

        auto selectLightTexture = [&](const kString &newUuid)
        {
            if (newUuid == light->getLightTextureUuid())
                return;
            const kString oldUuid = light->getLightTextureUuid();
            kTexture2D *newTex = newUuid.empty()
                                     ? nullptr
                                     : mgr->getProjectTexture(newUuid, "lightCookieMap");
            light->setLightTextureUuid(newUuid);
            light->setLightTexture(newTex);
            mgr->projectSaved = false;
            kLight *cap = light;
            Manager *mgrCap = mgr;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, oldUuid, mgrCap]()
                {
                    cap->setLightTextureUuid(oldUuid);
                    cap->setLightTexture(oldUuid.empty()
                                             ? nullptr
                                             : mgrCap->getProjectTexture(oldUuid, "lightCookieMap"));
                },
                [cap, newUuid, mgrCap]()
                {
                    cap->setLightTextureUuid(newUuid);
                    cap->setLightTexture(newUuid.empty()
                                             ? nullptr
                                             : mgrCap->getProjectTexture(newUuid, "lightCookieMap"));
                }));
        };

        const kString curUuid = light->getLightTextureUuid();
        std::string curName = "(None)";
        bool curFound = curUuid.empty();
        for (const LightTexAsset &t : texAssets)
        {
            if (t.uuid == curUuid)
            {
                curName = t.name;
                curFound = true;
                break;
            }
        }
        if (!curUuid.empty() && !curFound)
            curName = "(Missing)";

        propLabel(gui, "Texture");
        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##LightCookie", curName.c_str()))
        {
            if (ImGui::Selectable("(None)##LightCookieNone", curUuid.empty()))
                selectLightTexture("");
            for (const LightTexAsset &t : texAssets)
            {
                const bool selectedItem = (t.uuid == curUuid);
                std::string item = t.name + "##lt_" + t.uuid;
                if (ImGui::Selectable(item.c_str(), selectedItem))
                    selectLightTexture(t.uuid);
                if (selectedItem)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (gui->isItemHovered())
            gui->setItemTooltip(
                "Projected light texture (cookie/gobo). Sun lights project along "
                "the light direction, spots project inside their cone, and point "
                "lights wrap it around themselves. Unset = plain light.");

        const bool hasCookie = !curUuid.empty();
        ImGui::BeginDisabled(!hasCookie);

        // UV scale / tiling
        {
            static float s_cookieScaleBefore = 1.0f;
            float sc = light->getLightTextureScale();
            const float scPre = sc;
            propLabel(gui, "Texture Scale");
            if (propFieldFloat("##LightCookieScale", &sc, 0.05f, 0.01f, 1000.0f, "%.2f"))
                light->setLightTextureScale(sc);
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "UV tiling multiplier. At 1: a sun repeats the texture every "
                    "20 world units, a spot fills its outer cone, and a point light "
                    "wraps once around itself. Higher = more repeats.");
            if (gui->isItemActivated())
                s_cookieScaleBefore = scPre;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getLightTextureScale();
                float before = s_cookieScaleBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]() { cap->setLightTextureScale(before); },
                    [cap, after]() { cap->setLightTextureScale(after); }));
            }
        }

        // Scroll speed
        {
            static float s_cookieSpeedBefore = 0.0f;
            float sp = light->getLightTextureScrollSpeed();
            const float spPre = sp;
            propLabel(gui, "Scroll Speed");
            if (propFieldFloat("##LightCookieSpeed", &sp, 0.01f, -100.0f, 100.0f, "%.2f"))
                light->setLightTextureScrollSpeed(sp);
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Texture tiles per second. 0 = static; negative scrolls the "
                    "opposite way.");
            if (gui->isItemActivated())
                s_cookieSpeedBefore = spPre;
            if (gui->isItemDeactivatedAfterEdit())
            {
                float after = light->getLightTextureScrollSpeed();
                float before = s_cookieSpeedBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]() { cap->setLightTextureScrollSpeed(before); },
                    [cap, after]() { cap->setLightTextureScrollSpeed(after); }));
            }
        }

        // Scroll direction (texture-space axis; the renderer normalises it)
        {
            static kVec2 s_cookieDirBefore(1.0f, 0.0f);
            const kVec2 curDir = light->getLightTextureScrollDirection();
            float dir[2] = {curDir.x, curDir.y};
            const kVec2 dirPre = curDir;
            propLabel(gui, "Scroll Direction");
            if (propFieldVec2("##LightCookieDir", dir, 0.01f, -100.0f, 100.0f, "%.2f"))
                light->setLightTextureScrollDirection(kVec2(dir[0], dir[1]));
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "Direction the texture scrolls in UV space. The vector is "
                    "normalised, so only its orientation matters.");
            if (gui->isItemActivated())
                s_cookieDirBefore = dirPre;
            if (gui->isItemDeactivatedAfterEdit())
            {
                kVec2 after = light->getLightTextureScrollDirection();
                kVec2 before = s_cookieDirBefore;
                kLight *cap = light;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]() { cap->setLightTextureScrollDirection(before); },
                    [cap, after]() { cap->setLightTextureScrollDirection(after); }));
            }
        }

        // Colored light (stained glass) vs luminance shadow mask
        {
            bool colored = light->getLightTextureColored();
            const bool before = colored;
            propLabel(gui, "Colored Light");
            if (propFieldBool("##LightCookieColored", &colored))
            {
                light->setLightTextureColored(colored);
                kLight *cap = light;
                const bool after = colored;
                mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                    [cap, before]() { cap->setLightTextureColored(before); },
                    [cap, after]() { cap->setLightTextureColored(after); }));
            }
            if (gui->isItemHovered())
                gui->setItemTooltip(
                    "On: the texture RGB tints the light (stained glass / coloured "
                    "window). Off: the texture luminance masks it as a fake shadow "
                    "(clouds / window frame).");
        }

        ImGui::EndDisabled();
    }

    propTableEnd(gui);
}

// ---------------------------------------------------------------------------
// Audio section
// ---------------------------------------------------------------------------
static void drawAudioSection(kGuiManager *gui, kObject *obj, Manager *mgr, bool isDirtyPrefab, ImTextureRef audioFileIcon)
{
    if (!sectionHeader(gui, "Audio Source", isDirtyPrefab))
        return;

    if (!beginPropTable(gui, "AudTable"))
        return;

    auto &sources = obj->getAudioSources();

    // Audio assets offered by the clip and cross-fade-target pickers.
    std::vector<std::string> audUuids = {""};
    std::vector<std::string> audNames = {"(None)"};
    for (const auto &kv : mgr->fileMap)
    {
        if (kv.second.type == "audio")
        {
            audUuids.push_back(kv.first);
            audNames.push_back(fs::path(kv.second.path).stem().string());
        }
    }
    std::vector<const char *> audNamePtrs;
    audNamePtrs.reserve(audNames.size());
    for (auto &n : audNames)
        audNamePtrs.push_back(n.c_str());

    {
        propLabel(gui, "Audio Clip");

        std::string assignedUuid = (sources.size() > 0) ? sources[0].audioFile : std::string("");
        int current = 0;
        for (size_t i = 0; i < audUuids.size(); ++i)
            if (audUuids[i] == assignedUuid)
            {
                current = (int)i;
                break;
            }

        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##AudClip", &current, audNamePtrs.data(), (int)audNamePtrs.size()))
        {
            if (sources.empty())
            {
                kAudioSource src;
                src.uuid = generateUuid();
                src.name = current > 0 ? audNames[current] : "Audio Source";
                src.audioFile = audUuids[current];
                src.isActive = true;
                src.playOnAwake = false;
                src.loop = false;
                src.volume = 1.0f;
                src.pitch = 1.0f;
                src.spatialize = true;
                src.attenuationModel = 2;
                obj->addAudioSource(src);
            }
            else
            {
                if (current == 0)
                {
                    obj->removeAudioSource(sources[0].uuid);
                }
                else
                {
                    sources[0].audioFile = audUuids[current];
                    sources[0].name = audNames[current];
                }
            }
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        // Waveform / thumbnail preview row — sits below Audio Clip, above Active.
        if (mgr->panelProject && current > 0)
        {
            gui->tableNextRow();
            gui->tableSetColumnIndex(1);
            ImTextureRef thumbIcon = mgr->panelProject->getThumbnailIcon(audUuids[current], audioFileIcon);
            float imgSize = 64.0f;
            ImGui::Image(thumbIcon, ImVec2(imgSize, imgSize));
        }
    }

    if (!sources.empty())
    {
        auto &src = sources[0];

        propLabel(gui, "Active");
        if (propFieldBool("##AudAct", &src.isActive))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        propLabel(gui, "Play On Awake");
        if (propFieldBool("##AudPOA", &src.playOnAwake))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        propLabel(gui, "Loop");
        if (propFieldBool("##AudLoop", &src.loop))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        propLabel(gui, "Volume");
        if (propFieldFloat("##AudVol", &src.volume, 0.01f, 0.0f, 5.0f, "%.2f"))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        propLabel(gui, "Pitch");
        if (propFieldFloat("##AudPitch", &src.pitch, 0.01f, 0.1f, 3.0f, "%.2f"))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        propLabel(gui, "3D Spatial");
        if (propFieldBool("##AudSpat", &src.spatialize))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }

        if (src.spatialize)
        {
            propLabel(gui, "Attenuation");
            const char *attModels[] = {"None", "Inverse", "Linear", "Exponential"};
            if (ImGui::Combo("##AudAtt", &src.attenuationModel, attModels, 4))
            {
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }

            propLabel(gui, "Min Distance");
            if (propFieldFloat("##AudMin", &src.minDistance, 0.1f, 0.0f, src.maxDistance))
            {
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }

            propLabel(gui, "Max Distance");
            if (propFieldFloat("##AudMax", &src.maxDistance, 1.0f, src.minDistance, 10000.0f))
            {
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
        }

        // --- Fades / cross-fade ---------------------------------------------
        propLabel(gui, "Fade In (s)");
        if (propFieldFloat("##AudFadeIn", &src.fadeIn, 0.05f, 0.0f, 60.0f, "%.2f"))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Seconds to fade in from silence when playback starts.");

        propLabel(gui, "Fade Out (s)");
        if (propFieldFloat("##AudFadeOut", &src.fadeOut, 0.05f, 0.0f, 60.0f, "%.2f"))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Seconds to fade out to silence when playback stops.");

        propLabel(gui, "Crossfade To");
        {
            int cfCurrent = 0;
            for (size_t i = 0; i < audUuids.size(); ++i)
                if (audUuids[i] == src.crossFadeTarget)
                {
                    cfCurrent = (int)i;
                    break;
                }
            gui->setNextItemWidth(-FLT_MIN);
            if (ImGui::Combo("##AudCrossTo", &cfCurrent, audNamePtrs.data(),
                             (int)audNamePtrs.size()))
            {
                src.crossFadeTarget = audUuids[cfCurrent];
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Clip to cross-fade into when this clip finishes "
                                  "(non-looping clips only).");
        }

        propLabel(gui, "Crossfade (s)");
        if (propFieldFloat("##AudCrossDur", &src.crossFadeDuration, 0.05f, 0.0f, 60.0f, "%.2f"))
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Duration of the cross-fade into the target clip.");
    }

    propTableEnd(gui);

    gui->spacing();
    if (!sources.empty())
    {
        bool playing = mgr->isAudioPreviewPlaying() &&
                       mgr->audioPreviewSourceUuid == sources[0].uuid;
        const char *label = playing ? "Stop" : "Play";
        if (playing)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.16f, 0.16f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.88f, 0.26f, 0.26f, 1.00f));
        }
        if (ImGui::Button(label, ImVec2(80, 0)))
            mgr->startAudioPreview(sources[0]);
        if (playing)
            ImGui::PopStyleColor(2);
    }
}

// ---------------------------------------------------------------------------
// Helper: collapsing section header with a small "+" button on the right.
// Returns true if the section is open.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Script picker helpers (used by the Scripts component)
//
// The picker lists every script source under Assets/: raw .as files and .logic
// node graphs. Picking a .as attaches that file directly; picking a .logic
// attaches the generated .as path under Library/GeneratedScripts/<logic-uuid>.as.
// The generated .as is produced when the .logic is saved in the Script Editor,
// so picking a .logic that hasn't been saved yet will only succeed once the
// user opens and saves it (buildScripts() warns "source missing" in the meantime).
// ---------------------------------------------------------------------------
namespace
{

    struct ScriptListEntry
    {
        std::string displayName;
        fs::path asPath;
    };

    std::vector<ScriptListEntry> collectProjectScripts(Manager *mgr)
    {
        std::vector<ScriptListEntry> out;
        if (!mgr || mgr->projectPath.empty())
            return out;

        fs::path assetsDir = mgr->projectPath / "Assets";
        if (!fs::exists(assetsDir))
            return out;

        fs::path genDir = mgr->projectPath / "Library" / "GeneratedScripts";

        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(assetsDir, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec)
                break;
            if (!it->is_regular_file())
                continue;
            const fs::path &p = it->path();
            std::string ext = p.extension().string();
            std::string rel = fs::relative(p, assetsDir, ec).generic_string();

            if (ext == ".as")
            {
                out.push_back({rel, p});
            }
            else if (ext == ".logic")
            {
                try
                {
                    std::ifstream f(p);
                    if (!f.is_open())
                        continue;
                    nlohmann::json j;
                    f >> j;
                    std::string uuid = j.value("uuid", std::string());
                    if (uuid.empty())
                        continue;
                    out.push_back({rel, genDir / (uuid + ".as")});
                }
                catch (...)
                {
                }
            }
        }

        std::sort(out.begin(), out.end(),
                  [](const ScriptListEntry &a, const ScriptListEntry &b)
                  { return a.displayName < b.displayName; });
        return out;
    }

    // Returns the human-friendly name for an attached script's stored fileName.
    // Generated scripts (under Library/GeneratedScripts/<uuid>.as) are mapped
    // back to the .logic file whose uuid produced them.
    std::string scriptDisplayName(Manager *mgr, const std::string &storedPath)
    {
        fs::path asPath(storedPath);
        if (!mgr || mgr->projectPath.empty())
            return asPath.filename().string();

        fs::path genDir = mgr->projectPath / "Library" / "GeneratedScripts";
        std::error_code ec;
        if (asPath.parent_path() != genDir)
            return asPath.filename().string();

        // Locate the .logic in Assets/ whose uuid matches the .as stem.
        std::string uuid = asPath.stem().string();
        fs::path assetsDir = mgr->projectPath / "Assets";
        if (!fs::exists(assetsDir))
            return asPath.filename().string();

        for (auto it = fs::recursive_directory_iterator(assetsDir, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec)
                break;
            if (!it->is_regular_file())
                continue;
            if (it->path().extension() != ".logic")
                continue;
            try
            {
                std::ifstream f(it->path());
                if (!f.is_open())
                    continue;
                nlohmann::json j;
                f >> j;
                if (j.value("uuid", std::string()) == uuid)
                    return it->path().filename().string();
            }
            catch (...)
            {
            }
        }
        return asPath.filename().string();
    }

    struct ScriptVariableDecl
    {
        std::string name;
        std::string typeName; ///< AngelScript type, e.g. "kAnimator@", "float".
    };

    // Extracts simple file-scope globals ("type name = value;") from a script
    // source file. Covers the generated .as from a .logic node graph as well as
    // hand-written scripts whose globals follow the same simple declaration form.
    std::vector<ScriptVariableDecl> collectScriptVariables(const std::string &asPath)
    {
        std::vector<ScriptVariableDecl> out;
        std::ifstream f(asPath);
        if (!f.is_open())
            return out;

        static const std::string kTypes[] = {
            "kAnimator@", "kAudioSource@", "kMaterial@", "kObject@",
            // UI widget handles generated for "UI -> Text / Image / Panel ..."
            // variables.
            "kUiText@", "kUiImage@", "kUiPanel@", "kUiButton@", "kUiSpacer@",
            "kUiLine@", "kUiScrollView@", "kUiProgressBar@", "kUiToggle@",
            "kUiSlider@", "kUiInputField@", "kUiParticle@",
            "kVec3", "string", "bool", "float", "int",
        };

        std::string line;
        while (std::getline(f, line))
        {
            size_t first = line.find_first_not_of(" \t");
            if (first == std::string::npos)
                continue;
            // Only file-scope globals (column 0) are script globals; function-local
            // declarations are indented and must not be exposed in the inspector.
            if (first != 0)
                continue;
            std::string stmt = line.substr(first);
            // Skip comments, preprocessor lines and block markers.
            if (stmt[0] == '/' || stmt[0] == '*' || stmt[0] == '#' ||
                stmt[0] == '{' || stmt[0] == '}')
                continue;

            size_t semi = stmt.find(';');
            if (semi == std::string::npos)
                continue;
            std::string decl = stmt.substr(0, semi);
            size_t eq = decl.find('=');
            if (eq == std::string::npos)
                continue;

            // The logic-graph compiler tags cinematic-typed variables with a
            // trailing "// @cinematic" comment. They are strings to AngelScript
            // but must surface as an asset-reference input in the Inspector.
            const bool cinematicMarker = stmt.find("// @cinematic") != std::string::npos;

            std::string lhs = decl.substr(0, eq);
            while (!lhs.empty() && (lhs.back() == ' ' || lhs.back() == '\t'))
                lhs.pop_back();

            for (const std::string &t : kTypes)
            {
                if (lhs.compare(0, t.size(), t) != 0)
                    continue;
                char after = (lhs.size() > t.size()) ? lhs[t.size()] : ' ';
                if (after != ' ' && after != '\t')
                    continue;

                std::string name = lhs.substr(t.size());
                size_t nfirst = name.find_first_not_of(" \t");
                if (nfirst == std::string::npos)
                    break;
                name = name.substr(nfirst);

                ScriptVariableDecl d;
                d.name     = name;
                d.typeName = (cinematicMarker && t == "string") ? "cinematic" : t;
                out.push_back(d);
                break;
            }
        }
        return out;
    }

    /**
     * @brief Converts an asset path into the value stored for a cinematic
     *        script variable.
     *
     * Cinematic variables are passed to the runtime as a path, so the Inspector
     * stores a project-relative path when the asset lives under the project root
     * and the original path otherwise.
     */
    std::string cinematicStoredPath(Manager *manager, const std::string &assetPath)
    {
        if (assetPath.empty())
            return std::string();
        fs::path p(assetPath);
        if (p.is_absolute() && manager)
        {
            std::error_code ec;
            fs::path rel = fs::relative(p, manager->projectPath, ec);
            std::string relStr = rel.generic_string();
            if (!ec && !relStr.empty() && relStr.rfind("..", 0) != 0)
                return relStr;
        }
        // Asset-registry paths are relative to the project's Assets/ folder, but
        // the value is passed straight to playCinematic(), which resolves from
        // the project root — store the project-relative form.
        std::string relStr = p.generic_string();
        if (relStr.rfind("Assets/", 0) != 0)
            relStr = (fs::path("Assets") / relStr).generic_string();
        return relStr;
    }

    // True when the given object matches a script-global handle-type variable:
    // kObject@ matches any object; the rest require the object to carry the
    // matching component (e.g. an animator for kAnimator@).
    bool scriptHandleTypeMatches(kObject *o, const std::string &typeName)
    {
        if (!o)
            return false;
        if (typeName == "kObject@")
            return true;
        if (typeName == "kAnimator@")
            return !o->getAnimatorRef().empty();
        if (typeName == "kAudioSource@")
            return !o->getAudioSources().empty();
        if (typeName == "kMaterial@")
            return o->getType() == NODE_TYPE_MESH;
        return false;
    }

} // namespace

// ---------------------------------------------------------------------------
// Particle section (shown between Transform and Scripts)
//
// Particle behaviour is authored in the Particle Editor (.particle asset), so
// the Inspector does not duplicate the emitter properties: it only links to the
// asset and offers an "Edit Particle" button that opens it in the editor.
// Saving there refreshes the scene objects and UI Particle widgets that use it.
// ---------------------------------------------------------------------------
static void drawParticleSection(kGuiManager *gui, kObject *obj, Manager *mgr, bool isDirtyPrefab = false)
{
	auto &particles = obj->getParticles();
	if (particles.empty())
		return;

	const kString assetUuid = mgr->getObjectParticleAsset(obj->getUuid());
	std::string assetName;
	if (!assetUuid.empty())
	{
		auto it = mgr->fileMap.find(assetUuid);
		if (it != mgr->fileMap.end())
			assetName = fs::path(it->second.path.c_str()).stem().string();
	}

	std::string header = assetName.empty() ? std::string("Particle")
	                                       : ("Particle - " + assetName);
	if (!sectionHeader(gui, header.c_str(), isDirtyPrefab))
		return;

	if (beginPropTable(gui, "ParticleTable"))
	{
		// Object-level Active flag (enabled by default). Unchecking stops the
		// particle from spawning while live particles finish their lifetime.
		propLabel(gui, "Active");
		bool active = obj->getActive();
		bool prevActive = active;
		if (propFieldBool("##ParticleObjActive", &active))
		{
			obj->setActive(active);
			mgr->projectSaved = false;
			mgr->refreshWindowTitle();
			kObject *cap = obj;
			bool before = prevActive;
			bool after = active;
			mgr->undoRedo.push(std::make_unique<PropertyCommand>(
				[cap, before]() { cap->setActive(before); },
				[cap, after]() { cap->setActive(after); }));
		}
		if (gui->isItemHovered())
			gui->setItemTooltip("Unchecked: stop spawning new particles; particles already alive finish their lifetime.");

		propLabel(gui, "Asset");
		if (assetName.empty())
			ImGui::TextDisabled("(not linked to a .particle asset)");
		else
			ImGui::TextUnformatted(assetName.c_str());

		propLabel(gui, "Emitters");
		ImGui::Text("%d", (int)particles.size());
		propTableEnd(gui);
	}

	gui->beginDisabled(assetUuid.empty());
	if (ImGui::Button("Edit Particle##ParticleEdit", ImVec2(-FLT_MIN, 0.0f)))
		mgr->openParticleAssetInEditor(assetUuid);
	gui->endDisabled();
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Open this particle asset in the Particle Editor. "
		                  "Emitter properties are edited there, not in the Inspector.");

	gui->spacing();
	gui->separator();
	gui->spacing();
}

// ---------------------------------------------------------------------------
// Audio Listener section
// ---------------------------------------------------------------------------
static void drawAudioListenerSection(kGuiManager *gui, kObject *obj, Manager *manager, bool isDirtyPrefab = false)
{
    if (obj->getAudioListeners().empty())
        return;

    if (!sectionHeader(gui, "Audio Listener", isDirtyPrefab))
        return;

    auto &l = obj->getAudioListeners()[0];
    ImGui::PushID(l.uuid.c_str());
    if (propFieldBool("Active##ListActive", &l.isActive))
        manager->projectSaved = false;
    ImGui::SameLine();
    ImGui::TextUnformatted("Audio Listener");
    ImGui::SameLine(ImGui::GetWindowWidth() - 28.0f);
    if (ImGui::SmallButton("x##RemList"))
    {
        obj->removeAudioListener(l.uuid);
        manager->projectSaved = false;
    }
    ImGui::PopID();

    gui->spacing();
}

// ---------------------------------------------------------------------------
// Editor gizmo section (empty objects)
//
// Configures the editor-only gizmo drawn for an empty object plus its own
// offset transform, which is independent of the object's own transform.
// ---------------------------------------------------------------------------
static void drawGizmoSection(kGuiManager *gui, kObject *obj, Manager *mgr)
{
    if (!sectionHeader(gui, "Gizmo", false))
        return;

    if (!beginPropTable(gui, "GizmoTable"))
        return;

    const char *shapeNames[] = {
        "None", "Image Icon", "Sphere", "Cube", "Diamond", "Triangle", "Capsule", "Cylinder"};
    int shapeIdx = (int)obj->getGizmoShape();
    propLabel(gui, "Shape");
    if (ImGui::Combo("##GizmoShape", &shapeIdx, shapeNames, IM_ARRAYSIZE(shapeNames)))
        mgr->setObjectGizmoShape(obj, (kGizmoShape)shapeIdx);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Editor-only gizmo drawn for this object (not visible in the Game view or at runtime).");

    // Offset transform — independent of the object's own transform. Greyed out
    // while the shape is None.
    gui->beginDisabled(shapeIdx == 0);

    {
        kVec3 p = obj->getGizmoOffsetPosition();
        float v[3] = {p.x, p.y, p.z};
        propLabel(gui, "Offset Position");
        if (propFieldVec3("##GizmoPos", v, 0.01f))
        {
            obj->setGizmoOffsetPosition(kVec3(v[0], v[1], v[2]));
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
    }

    {
        kVec3 euler = glm::degrees(glm::eulerAngles(obj->getGizmoOffsetRotation()));
        float v[3] = {euler.x, euler.y, euler.z};
        propLabel(gui, "Offset Rotation");
        if (propFieldVec3("##GizmoRot", v, 0.5f))
        {
            obj->setGizmoOffsetRotation(kQuat(glm::radians(kVec3(v[0], v[1], v[2]))));
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
    }

    {
        kVec3 s = obj->getGizmoOffsetScale();
        float v[3] = {s.x, s.y, s.z};
        propLabel(gui, "Offset Scale");
        if (propFieldVec3("##GizmoScale", v, 0.01f))
        {
            obj->setGizmoOffsetScale(kVec3(v[0], v[1], v[2]));
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
    }

    gui->endDisabled();

    propTableEnd(gui);

    gui->spacing();
}

// ---------------------------------------------------------------------------
// Ingame UI section (world-space / 3D GUI placement)
// ---------------------------------------------------------------------------
static void drawUiObjectSection(kGuiManager *gui, kObject *obj, Manager *mgr)
{
    const kString objectUuid = obj->getUuid();
    kString currentAsset = mgr->getObjectUiAsset(objectUuid);
    if (currentAsset.empty())
        return;

    if (!sectionHeader(gui, "Ingame UI", false))
        return;

    if (!beginPropTable(gui, "UiObjectTable"))
        return;

    // Layout asset picker. The registry owns the link (there is no field on the
    // object), so changes are made directly through Manager.
    std::vector<std::pair<kString, kString>> uiAssets; // asset UUID, display name
    kString currentName = "(missing)";
    for (const auto &entry : mgr->fileMap)
    {
        if (entry.second.type != "ui")
            continue;
        const kString name = fs::path(entry.second.path).filename().string();
        uiAssets.emplace_back(entry.first, name);
        if (entry.first == currentAsset)
            currentName = name;
    }
    std::sort(uiAssets.begin(), uiAssets.end(),
              [](const auto &a, const auto &b)
              {
                  if (a.second != b.second)
                      return a.second < b.second;
                  return a.first < b.first;
              });

    propLabel(gui, "UI Layout");
    if (ImGui::BeginCombo("##UiObjectAsset", currentName.c_str()))
    {
        if (ImGui::Selectable("(None)", false))
        {
            mgr->setObjectUiAsset(objectUuid, "");
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        for (const auto &asset : uiAssets)
        {
            const bool selected = asset.first == currentAsset;
            if (ImGui::Selectable(asset.second.c_str(), selected))
            {
                mgr->setObjectUiAsset(objectUuid, asset.first);
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (selected)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (gui->isItemHovered())
        gui->setItemTooltip("The .ui layout this scene object displays. In 3D mode it is "
                            "rendered onto the object's XY plane.");

    Manager::UiObjectSettings settings = mgr->getUiObjectSettings(objectUuid);
    bool changed = false;

    propLabel(gui, "3D World Space");
    if (propFieldBool("##UiWorldSpace", &settings.worldSpace))
        changed = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Place the 2D GUI on a plane in the 3D scene. Position, rotation and "
                            "scale of this object place and size the panel.");

    gui->beginDisabled(!settings.worldSpace);

    propLabel(gui, "Interactive");
    if (propFieldBool("##UiInteractive", &settings.interactive))
        changed = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Project the Game-view mouse/touch pointer onto the plane and forward "
                            "hover, press, click and release events to the 2D GUI runtime.");

    propLabel(gui, "Pixels / Unit");
    if (propFieldSliderFloat("##UiPixelsPerUnit", &settings.pixelsPerUnit,
                             64.0f, 2048.0f, "%.0f"))
        changed = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Resolution of the off-screen 2D GUI render target, per world unit of "
                            "the object's XY scale. Capped at 2048 pixels on the longest side.");

    propLabel(gui, "Canvas Background");
    if (propFieldBool("##UiCanvasBackground", &settings.canvasBackground))
        changed = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Fill the panel with the layout's canvas colour. Leave off to match the "
                            "transparent screen-space HUD look.");

    gui->endDisabled();

    if (changed)
    {
        mgr->setUiObjectSettings(objectUuid, settings);
        mgr->projectSaved = false;
        mgr->refreshWindowTitle();
    }

    propTableEnd(gui);
    gui->spacing();
}

static void drawLightProbeGroupSection(kGuiManager *gui, kLightProbeGroup *group, Manager *mgr)
{
    if (!sectionHeader(gui, "Light Probe Group", false))
        return;

    int count = 0;
    if (group)
    {
        for (kObject *child : group->getChildren())
            if (dynamic_cast<kLightProbe *>(child))
                ++count;
    }

    if (beginPropTable(gui, "LightProbeGroupTable"))
    {
        propLabel(gui, "Probes");
        ImGui::Text("%d", count);
        if (group)
        {
            propLabel(gui, "Probe Size");
            float probeSize = group->getProbeSize();
            gui->setNextItemWidth(-FLT_MIN);
            if (propFieldFloat("##LightProbeGroupProbeSize", &probeSize, 0.05f, 0.05f,
                               1000.0f, "%.2f m"))
            {
                group->setProbeSize(probeSize);
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (gui->isItemHovered())
                gui->setItemTooltip("Size of each probe in this group. Changing it resizes every "
                                    "child probe (sphere and influence radius). Auto Add Probes "
                                    "spaces probes by this size (a smaller size packs more probes "
                                    "into the same volume).");
            propLabel(gui, "Show Probes");
            bool showProbes = group->getProbesVisible();
            if (propFieldBool("##LightProbeGroupShowProbes", &showProbes))
            {
                group->setProbesVisible(showProbes);
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (gui->isItemHovered())
                gui->setItemTooltip("Toggle the viewport display of every probe in this group. "
                                    "Hidden probes still contribute to baked lighting.");
        }
        propLabel(gui, "Volume");
        ImGui::TextWrapped("Scale and move this group's transform to define where probes are placed.");
        propTableEnd(gui);
    }

    if (ImGui::Button("Add Probe##LightProbeGroup", ImVec2(-FLT_MIN, 0.0f)))
        mgr->addLightProbeToSelectedGroup();
    if (ImGui::Button("Auto Add Probes##LightProbeGroup", ImVec2(-FLT_MIN, 0.0f)))
        mgr->autoAddLightProbesToSelectedGroup();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Places probes inside this group near scene geometry, spaced by the group's Probe Size. Scale the group over the area first.");
    gui->beginDisabled(count == 0);
    if (ImGui::Button("Clear Probes##LightProbeGroup", ImVec2(-FLT_MIN, 0.0f)))
        mgr->clearLightProbesInSelectedGroup();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Removes every light probe from this group.");
    gui->endDisabled();
    ImGui::TextDisabled("Each child probe has its own influence radius and affected layers.");
}

static void drawReflectionProbeGroupSection(kGuiManager *gui, kReflectionProbeGroup *group, Manager *mgr)
{
    if (!sectionHeader(gui, "Reflection Probe Group", false))
        return;

    int count = 0;
    if (group)
    {
        for (kObject *child : group->getChildren())
            if (dynamic_cast<kReflectionProbe *>(child))
                ++count;
    }

    if (beginPropTable(gui, "ReflectionProbeGroupTable"))
    {
        propLabel(gui, "Probes");
        ImGui::Text("%d", count);
        if (group)
        {
            propLabel(gui, "Probe Size");
            float probeSize = group->getProbeSize();
            gui->setNextItemWidth(-FLT_MIN);
            if (propFieldFloat("##ReflectionProbeGroupProbeSize", &probeSize, 0.05f, 0.05f,
                               1000.0f, "%.2f m"))
            {
                group->setProbeSize(probeSize);
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (gui->isItemHovered())
                gui->setItemTooltip("Size of each probe in this group. Changing it resizes every "
                                    "child probe (sphere and influence radius). Auto Add Probes "
                                    "spaces probes by this size (a smaller size packs more probes "
                                    "into the same volume).");
            propLabel(gui, "Show Probes");
            bool showProbes = group->getProbesVisible();
            if (propFieldBool("##ReflectionProbeGroupShowProbes", &showProbes))
            {
                group->setProbesVisible(showProbes);
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (gui->isItemHovered())
                gui->setItemTooltip("Toggle the viewport display of every probe in this group. "
                                    "Hidden probes still contribute to baked lighting.");
            propLabel(gui, "Static mesh only");
            bool staticMeshOnly = group->getStaticMeshOnly();
            if (propFieldBool("##ReflectionProbeGroupStaticMeshOnly", &staticMeshOnly))
            {
                group->setStaticMeshOnly(staticMeshOnly);
                mgr->projectSaved = false;
                mgr->refreshWindowTitle();
            }
            if (gui->isItemHovered())
                gui->setItemTooltip("When checked, only static meshes are rendered into this "
                                    "group's reflection cubemaps during baking. Uncheck to also "
                                    "capture dynamic meshes.");
        }
        propLabel(gui, "Volume");
        ImGui::TextWrapped("Scale and move this group's transform to define where probes are placed.");
        propTableEnd(gui);
    }

    if (ImGui::Button("Add Probe##ReflectionProbeGroup", ImVec2(-FLT_MIN, 0.0f)))
        mgr->addReflectionProbeToSelectedGroup();
    if (ImGui::Button("Auto Add Probes##ReflectionProbeGroup", ImVec2(-FLT_MIN, 0.0f)))
        mgr->autoAddReflectionProbesToSelectedGroup();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Places probes inside this group near scene geometry, spaced by the group's Probe Size. Scale the group over the area first.");
    gui->beginDisabled(count == 0);
    if (ImGui::Button("Clear Probes##ReflectionProbeGroup", ImVec2(-FLT_MIN, 0.0f)))
        mgr->clearReflectionProbesInSelectedGroup();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Removes every reflection probe from this group.");
    gui->endDisabled();
    ImGui::TextDisabled("Each child probe has its own influence radius and affected layers.");
}

static bool drawProbeLayerMaskCombo(kGuiManager *gui, Manager *mgr, uint32_t &mask,
                                    const char *id)
{
    kString preview = layerMaskPreview(mgr->layerSettings.layers, mask);
    gui->setNextItemWidth(-FLT_MIN);
    bool changed = false;
    if (ImGui::BeginCombo(id, preview.c_str()))
    {
        for (size_t i = 0; i < mgr->layerSettings.layers.size() && i < 32; ++i)
        {
            bool on = (mask & (1u << i)) != 0u;
            if (propFieldBool(mgr->layerSettings.layers[i].c_str(), &on))
            {
                if (on)
                    mask |= (1u << i);
                else
                    mask &= ~(1u << i);
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    if (gui->isItemHovered())
        gui->setItemTooltip("A mesh is affected when it shares at least one of these layers. "
                            "This is independent of the probe object's own Layer.");
    return changed;
}

static void drawLightProbeSection(kGuiManager *gui, kLightProbe *probe, Manager *mgr)
{
    if (!sectionHeader(gui, "Light Probe", false))
        return;
    if (beginPropTable(gui, "LightProbeTable"))
    {
        propLabel(gui, "Baked");
        ImGui::TextUnformatted(probe->isBaked() ? "Yes" : "No");
        propLabel(gui, "Irradiance");
        if (probe->isBaked())
        {
            const kVec3 i = probe->getBakedIrradiance();
            ImGui::Text("%.3f, %.3f, %.3f", i.x, i.y, i.z);
        }
        else
            ImGui::TextDisabled("Run Generate Lighting to bake.");

        propLabel(gui, "Influence Radius");
        float radius = probe->getInfluenceRadius();
        gui->setNextItemWidth(-FLT_MIN);
        if (propFieldFloat("##LightProbeInfluence", &radius, 0.1f, 0.0f, 10000.0f, "%.2f m"))
        {
            probe->setInfluenceRadius(radius);
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        if (gui->isItemHovered())
            gui->setItemTooltip("Nearby non-lightmapped meshes use this probe. 0 = unlimited range.");

        propLabel(gui, "Affected Layers");
        uint32_t mask = probe->getAffectLayerMask();
        if (drawProbeLayerMaskCombo(gui, mgr, mask, "##LightProbeLayers"))
        {
            probe->setAffectLayerMask(mask);
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        propTableEnd(gui);
    }
}

static void drawReflectionProbeSection(kGuiManager *gui, kReflectionProbe *probe, Manager *mgr)
{
    if (!sectionHeader(gui, "Reflection Probe", false))
        return;
    if (beginPropTable(gui, "ReflectionProbeTable"))
    {
        propLabel(gui, "Baked");
        ImGui::TextUnformatted(probe->isBaked() ? "Yes" : "No");
        propLabel(gui, "Cubemap");
        if (probe->isBaked() || !probe->getCubemapBasePath().empty())
            ImGui::TextWrapped("%s", probe->getCubemapBasePath().c_str());
        else
            ImGui::TextDisabled("Run Generate Lighting to bake.");

        propLabel(gui, "Influence Radius");
        float radius = probe->getInfluenceRadius();
        gui->setNextItemWidth(-FLT_MIN);
        if (propFieldFloat("##ReflectionProbeInfluence", &radius, 0.1f, 0.0f, 10000.0f, "%.2f m"))
        {
            probe->setInfluenceRadius(radius);
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        if (gui->isItemHovered())
            gui->setItemTooltip("Meshes whose bounds centre is inside this radius use this reflection cubemap. 0 = unlimited range.");

        propLabel(gui, "Affected Layers");
        uint32_t mask = probe->getAffectLayerMask();
        if (drawProbeLayerMaskCombo(gui, mgr, mask, "##ReflectionProbeLayers"))
        {
            probe->setAffectLayerMask(mask);
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
        }
        propTableEnd(gui);
    }
}

// ---------------------------------------------------------------------------
// Scripts section (Physics / Scripts)
// ---------------------------------------------------------------------------
static void drawScriptsSection(kGuiManager *gui, kObject *obj, Manager *manager, bool isDirtyPrefab = false)
{
    gui->spacing();
    gui->separatorText("Components");
    gui->spacing();

    // Each section renders only when its data is present. To add a
    // script, click the button at the bottom — that opens a popup with
    // every available script type.

    // ── Physics ─────────────────────────────────────────────────────────────
    if (obj->getHasPhysicsDesc())
    {
        if (sectionHeader(gui, "Physics", isDirtyPrefab))
        {
            kPhysicsObjectDesc &desc = obj->getPhysicsDesc();
            const bool dynamic = (desc.type == kPhysicsObjectType::Dynamic);

            if (beginPropTable(gui, "PhysTable"))
            {
                // Body type — Mesh shape disallows Dynamic / Trigger in Jolt,
                // so we grey those out instead of silently coercing on Play.
                const char *bodyNames[] = {"Dynamic", "Static", "Kinematic", "Trigger"};
                int bodyIdx = (int)desc.type;
                const bool needsStaticBody =
                    (desc.shape.type == kPhysicsShapeType::Mesh ||
                     desc.shape.type == kPhysicsShapeType::Plane);
                propLabel(gui, "Body Type");
                if (ImGui::BeginCombo("##PhysBody", bodyNames[bodyIdx]))
                {
                    for (int i = 0; i < 4; ++i)
                    {
                        bool allowed = !needsStaticBody ||
                                       i == (int)kPhysicsObjectType::Static ||
                                       i == (int)kPhysicsObjectType::Kinematic;
                        bool selected = (i == bodyIdx);
                        if (ImGui::Selectable(bodyNames[i], selected,
                                              allowed ? 0 : ImGuiSelectableFlags_Disabled))
                        {
                            desc.type = (kPhysicsObjectType)i;
                            manager->projectSaved = false;
                        }
                        if (selected)
                            ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }

                // Layer — bodies only interact with other bodies on the same
                // named layer. An "Edit Layers..." item manages the project list.
                {
                    std::string currentLayer = desc.layer;
                    if (currentLayer.empty()) currentLayer = "Default";
                    // Fall back to "Default" if the stored layer no longer exists.
                    bool found = false;
                    for (const auto &l : manager->layerSettings.layers)
                        if (l == currentLayer) { found = true; break; }
                    if (!found)
                    {
                        currentLayer = "Default";
                        desc.layer = "Default";
                    }
                    propLabel(gui, "Layer");
                    if (ImGui::BeginCombo("##PhysLayer", currentLayer.c_str()))
                    {
                        for (const auto &l : manager->layerSettings.layers)
                        {
                            bool selected = (l == currentLayer);
                            if (ImGui::Selectable(l.c_str(), selected))
                            {
                                desc.layer = l;
                                manager->projectSaved = false;
                            }
                        }
                        ImGui::Separator();
                        if (ImGui::Selectable("Edit Layers..."))
                            manager->showLayerEditor = true;
                        ImGui::EndCombo();
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Objects only collide with other objects on the same physics layer.");
                }

                // Shape
                const char *shapeNames[] = {
                    "Sphere", "Box", "Capsule", "Cylinder", "Convex Hull", "Mesh", "Plane"};
                int shapeIdx = (int)desc.shape.type;
                propLabel(gui, "Shape");
                if (ImGui::Combo("##PhysShape", &shapeIdx, shapeNames,
                                 IM_ARRAYSIZE(shapeNames)))
                {
                    desc.shape.type = (kPhysicsShapeType)shapeIdx;
                    // Mesh and Plane can only be Static/Kinematic in Jolt;
                    // auto-coerce so the body-type combo doesn't sit on an
                    // illegal value.
                    const bool needsStatic =
                        (desc.shape.type == kPhysicsShapeType::Mesh ||
                         desc.shape.type == kPhysicsShapeType::Plane);
                    if (needsStatic &&
                        desc.type != kPhysicsObjectType::Static &&
                        desc.type != kPhysicsObjectType::Kinematic)
                        desc.type = kPhysicsObjectType::Static;
                    manager->projectSaved = false;
                }

                // Shape params
                switch (desc.shape.type)
                {
                case kPhysicsShapeType::Box:
                {
                    float he[3] = {desc.shape.halfExtents.x, desc.shape.halfExtents.y, desc.shape.halfExtents.z};
                    propLabel(gui, "Half Extents");
                    if (propFieldVec3("##PhysHE", he, 0.01f, 0.001f, 1000.0f))
                    {
                        desc.shape.halfExtents = kVec3(he[0], he[1], he[2]);
                        manager->projectSaved = false;
                    }
                    break;
                }
                case kPhysicsShapeType::Sphere:
                    propLabel(gui, "Radius");
                    if (propFieldFloat("##PhysR", &desc.shape.radius, 0.01f, 0.001f, 1000.0f))
                        manager->projectSaved = false;
                    break;
                case kPhysicsShapeType::Capsule:
                case kPhysicsShapeType::Cylinder:
                    propLabel(gui, "Radius");
                    if (propFieldFloat("##PhysR", &desc.shape.radius, 0.01f, 0.001f, 1000.0f))
                        manager->projectSaved = false;
                    propLabel(gui, "Height");
                    if (propFieldFloat("##PhysH", &desc.shape.height, 0.01f, 0.001f, 1000.0f))
                        manager->projectSaved = false;
                    break;
                case kPhysicsShapeType::ConvexHull:
                case kPhysicsShapeType::Mesh:
                {
                    propLabel(gui, "Source");
                    ImGui::TextDisabled(desc.shape.type == kPhysicsShapeType::Mesh
                                            ? "Object's mesh (static / kinematic only)"
                                            : "Object's mesh (convex hull)");

                    // Per-axis stretch applied via Jolt's ScaledShape.
                    float sc[3] = {desc.shape.customScale.x,
                                   desc.shape.customScale.y,
                                   desc.shape.customScale.z};
                    propLabel(gui, "Size");
                    if (propFieldVec3("##PhysScale", sc, 0.01f, 0.01f, 1000.0f, "%.3f"))
                    {
                        desc.shape.customScale = kVec3(sc[0], sc[1], sc[2]);
                        manager->projectSaved = false;
                    }
                    break;
                }
                case kPhysicsShapeType::Plane:
                {
                    propLabel(gui, "Source");
                    ImGui::TextDisabled("Object's +Y axis (static / kinematic only)");

                    // Plane is mathematically infinite; halfExtents.x/z
                    // drive the broadphase rectangle so a finite size is
                    // useful for picking and gameplay queries.
                    float he[3] = {desc.shape.halfExtents.x,
                                   desc.shape.halfExtents.y,
                                   desc.shape.halfExtents.z};
                    propLabel(gui, "Half Size");
                    if (propFieldVec3("##PlaneHE", he, 0.05f, 0.1f, 10000.0f, "%.2f"))
                    {
                        desc.shape.halfExtents = kVec3(he[0], he[1], he[2]);
                        manager->projectSaved = false;
                    }
                    break;
                }
                }

                // Collider offset from the object's pivot. The collider shape
                // is translated/rotated by these values relative to the body,
                // so a collider can be nudged off the object's origin.
                {
                    float offPos[3] = {desc.offsetPosition.x, desc.offsetPosition.y, desc.offsetPosition.z};
                    propLabel(gui, "Offset Position");
                    if (propFieldVec3("##PhysOffPos", offPos, 0.01f, -10000.0f, 10000.0f, "%.3f"))
                    {
                        desc.offsetPosition = kVec3(offPos[0], offPos[1], offPos[2]);
                        manager->projectSaved = false;
                    }

                    // Offset rotation is authored in Euler degrees and stored as
                    // a quaternion.
                    kVec3 offEuler = glm::degrees(glm::eulerAngles(desc.offsetRotation));
                    float offRot[3] = {offEuler.x, offEuler.y, offEuler.z};
                    propLabel(gui, "Offset Rotation");
                    if (propFieldVec3("##PhysOffRot", offRot, 0.5f, -360.0f, 360.0f, "%.1f"))
                    {
                        desc.offsetRotation = kQuat(glm::radians(kVec3(offRot[0], offRot[1], offRot[2])));
                        manager->projectSaved = false;
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Collider offset from the object's pivot.");
                }

                // Mass / damping / gravity-factor are Dynamic-only; greyed
                // out otherwise so the user still sees the value.
                gui->beginDisabled(!dynamic);
                propLabel(gui, "Mass (kg)");
                if (propFieldFloat("##PhysMass", &desc.mass, 0.05f, 0.001f, 10000.0f, "%.3f"))
                    manager->projectSaved = false;
                gui->endDisabled();

                propLabel(gui, "Friction");
                if (propFieldFloat("##PhysFr", &desc.friction, 0.01f, 0.0f, 1.0f, "%.2f"))
                    manager->projectSaved = false;

                propLabel(gui, "Restitution");
                if (propFieldFloat("##PhysRest", &desc.restitution, 0.01f, 0.0f, 1.0f, "%.2f"))
                    manager->projectSaved = false;

                gui->beginDisabled(!dynamic);
                propLabel(gui, "Linear Damping");
                if (propFieldFloat("##PhysLD", &desc.linearDamping, 0.01f, 0.0f, 10.0f, "%.3f"))
                    manager->projectSaved = false;

                propLabel(gui, "Angular Damping");
                if (propFieldFloat("##PhysAD", &desc.angularDamping, 0.01f, 0.0f, 10.0f, "%.3f"))
                    manager->projectSaved = false;

                propLabel(gui, "Gravity Factor");
                if (propFieldFloat("##PhysGF", &desc.gravityFactor, 0.01f, -10.0f, 10.0f, "%.2f"))
                    manager->projectSaved = false;
                gui->endDisabled();

                propTableEnd(gui);
            }

            gui->spacing();
            if (ImGui::SmallButton("Remove Physics##RemPhys"))
            {
                obj->setHasPhysicsDesc(false);
                manager->projectSaved = false;
            }
        }
        gui->spacing();
    }

    // ── Character Controller ────────────────────────────────────────────────
    if (obj->getHasCharacterDesc())
    {
        if (sectionHeader(gui, "Character Controller", isDirtyPrefab))
        {
            kCharacterControllerDesc &cd = obj->getCharacterDesc();

            if (beginPropTable(gui, "CharTable"))
            {
                propLabel(gui, "Radius");
                if (propFieldFloat("##CCRad", &cd.radius, 0.01f, 0.01f, 100.0f, "%.3f"))
                    manager->projectSaved = false;

                propLabel(gui, "Height");
                if (propFieldFloat("##CCHt", &cd.height, 0.01f, 0.05f, 100.0f, "%.3f"))
                    manager->projectSaved = false;

                propLabel(gui, "Mass (kg)");
                if (propFieldFloat("##CCMass", &cd.mass, 0.5f, 0.1f, 10000.0f, "%.2f"))
                    manager->projectSaved = false;

                propLabel(gui, "Friction");
                if (propFieldFloat("##CCFr", &cd.friction, 0.01f, 0.0f, 1.0f, "%.2f"))
                    manager->projectSaved = false;

                propLabel(gui, "Slope Limit");
                if (propFieldFloat("##CCSlope", &cd.slopeLimit, 0.5f, 0.0f, 89.0f, "%.1f"))
                    manager->projectSaved = false;

                propLabel(gui, "Step Height");
                if (propFieldFloat("##CCStep", &cd.stepHeight, 0.01f, 0.0f, 10.0f, "%.3f"))
                    manager->projectSaved = false;

                propLabel(gui, "Gravity Factor");
                if (propFieldFloat("##CCGF", &cd.gravityFactor, 0.01f, -10.0f, 10.0f, "%.2f"))
                    manager->projectSaved = false;

                propTableEnd(gui);
            }

            gui->spacing();
            if (ImGui::SmallButton("Remove Character##RemChar"))
            {
                obj->setHasCharacterDesc(false);
                manager->projectSaved = false;
            }
        }
        gui->spacing();
    }

    // ── Navigation ───────────────────────────────────────────────────────────
    // Bakes a nav mesh from the scene's static meshes (all, or within an area
    // box centred on this object). Baking is an editor action; the result is
    // held by the Manager, not serialized.
    if (obj->getHasNavMeshDesc())
    {
        if (sectionHeader(gui, "Navigation", isDirtyPrefab))
        {
            kNavMeshDesc &nd = obj->getNavMeshDesc();

            // Geometry source: All vs Area. Radio buttons don't fit the
            // label/widget table layout, so we draw this row inline.
            ImGui::TextUnformatted("Source:");
            ImGui::SameLine();
            if (ImGui::RadioButton("All##NavAll", !nd.useArea))
            {
                nd.useArea = false;
                manager->projectSaved = false;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("Area##NavArea", nd.useArea))
            {
                nd.useArea = true;
                manager->projectSaved = false;
            }

            if (beginPropTable(gui, "NavTable"))
            {
                if (nd.useArea)
                {
                    float sz[3] = {nd.areaSize.x, nd.areaSize.y, nd.areaSize.z};
                    propLabel(gui, "Area Size");
                    if (propFieldVec3("##NavSz", sz, 0.1f, 0.1f, 100000.0f))
                    {
                        nd.areaSize = kVec3(sz[0], sz[1], sz[2]);
                        manager->projectSaved = false;
                    }
                }

                propLabel(gui, "Agent Radius");
                if (propFieldFloat("##NavAR", &nd.config.agentRadius, 0.01f, 0.01f, 100.0f, "%.2f"))
                    manager->projectSaved = false;
                propLabel(gui, "Agent Height");
                if (propFieldFloat("##NavAH", &nd.config.agentHeight, 0.01f, 0.01f, 100.0f, "%.2f"))
                    manager->projectSaved = false;
                propLabel(gui, "Max Climb");
                if (propFieldFloat("##NavMC", &nd.config.agentMaxClimb, 0.01f, 0.0f, 100.0f, "%.2f"))
                    manager->projectSaved = false;
                propLabel(gui, "Max Slope");
                if (propFieldFloat("##NavMS", &nd.config.agentMaxSlope, 0.5f, 0.0f, 89.0f, "%.1f"))
                    manager->projectSaved = false;
                propLabel(gui, "Cell Size");
                if (propFieldFloat("##NavCS", &nd.config.cellSize, 0.01f, 0.01f, 10.0f, "%.2f"))
                    manager->projectSaved = false;

                propTableEnd(gui);
            }

            if (nd.useArea)
                ImGui::TextDisabled("  Box is centred on this object's position.");

            gui->spacing();

            if (ImGui::Button("Bake##Nav", ImVec2(80, 0)))
                manager->bakeNavMesh(obj);
            ImGui::SameLine();
            if (ImGui::Button("Clear##Nav", ImVec2(80, 0)))
                manager->clearNavMesh(obj);
            ImGui::SameLine();
            if (manager->isNavMeshBaked(obj))
                ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "Baked");
            else
                ImGui::TextDisabled("Not baked");

            gui->spacing();
            if (ImGui::SmallButton("Remove Navigation##RemNav"))
            {
                manager->clearNavMesh(obj);
                obj->setHasNavMeshDesc(false);
                manager->projectSaved = false;
            }
        }
        gui->spacing();
    }

    // ── Animator ────────────────────────────────────────────────────────────
    if (!obj->getAnimatorRef().empty())
    {
        kString assigned = obj->getAnimatorRef();

        if (sectionHeader(gui, "Animator", isDirtyPrefab))
        {
            // Show the assigned animator name
            std::string displayName = assigned;
            auto it = manager->fileMap.find(assigned);
            if (it != manager->fileMap.end())
                displayName = fs::path(it->second.path).stem().string();
            else
            {
                // Truncate UUID for display
                if (displayName.size() > 16)
                    displayName = displayName.substr(0, 8) + "...";
            }

            gui->textUnformatted(displayName.c_str());

            // Remove button
            if (ImGui::SmallButton("x##RemAnim"))
            {
                obj->setAnimatorRef("");
                manager->projectSaved = false;
                manager->refreshWindowTitle();
            }

            gui->spacing();
        }
        gui->spacing();
    }

    // ── Scripts ─────────────────────────────────────────────────────────────
    if (!obj->getScripts().empty())
    {
        if (sectionHeader(gui, "Scripts", isDirtyPrefab))
        {
            auto &scripts = obj->getScripts();
            kString toRemove;

            // Cinematic-variable picker state. The modal is opened after the
            // per-script PushID scopes unwind so OpenPopup and BeginPopupModal
            // share the same ID scope (see UI_Rules.md).
            static bool        s_cinePickerRequest = false;
            static std::string s_cineScriptUuid;
            static std::string s_cineVarName;
            static std::string s_cineSelected;
            static char        s_cineSearch[128] = "";
            for (auto &s : scripts)
            {
                ImGui::PushID(s.uuid.c_str());
                if (propFieldBool("##ScActive", &s.isActive))
                    manager->projectSaved = false;
                ImGui::SameLine();
                ImGui::TextUnformatted(scriptDisplayName(manager, s.fileName).c_str());
                ImGui::SameLine(ImGui::GetWindowWidth() - 28.0f);
                if (ImGui::SmallButton("x##RemSc"))
                    toRemove = s.uuid;

                // Expose script-scope globals (logic-graph variables and .as
                // globals) so the user can assign values or object references.
                std::vector<ScriptVariableDecl> vars = collectScriptVariables(s.fileName);
                if (!vars.empty())
                {
                    for (const auto &decl : vars)
                    {
                        kScriptVarBinding *binding = nullptr;
                        for (auto &b : s.variableBindings)
                        {
                            if (b.name == decl.name)
                            {
                                binding = &b;
                                break;
                            }
                        }
                        if (!binding)
                        {
                            kScriptVarBinding nb;
                            nb.name     = decl.name;
                            nb.typeName = decl.typeName;
                            s.variableBindings.push_back(nb);
                            binding = &s.variableBindings.back();
                        }

                        ImGui::PushID(decl.name.c_str());
                        ImGui::TextUnformatted(decl.name.c_str());
                        ImGui::SameLine(150.0f);
                        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 20.0f);

                        if (decl.typeName == "int")
                        {
                            int iv = (int)binding->valueFloat[0];
                            if (propFieldInt("##scvar", &iv, 1.0f))
                            {
                                binding->valueFloat[0] = (float)iv;
                                binding->assigned = true;
                                manager->projectSaved = false;
                            }
                        }
                        else if (decl.typeName == "float")
                        {
                            if (propFieldFloat("##scvar", &binding->valueFloat[0], 0.05f))
                            {
                                binding->assigned = true;
                                manager->projectSaved = false;
                            }
                        }
                        else if (decl.typeName == "bool")
                        {
                            if (propFieldBool("##scvar", &binding->valueBool))
                            {
                                binding->assigned = true;
                                manager->projectSaved = false;
                            }
                        }
                        else if (decl.typeName == "kVec3")
                        {
                            float v[3] = {binding->valueFloat[0],
                                          binding->valueFloat[1],
                                          binding->valueFloat[2]};
                            if (propFieldVec3("##scvar", v, 0.05f))
                            {
                                binding->valueFloat[0] = v[0];
                                binding->valueFloat[1] = v[1];
                                binding->valueFloat[2] = v[2];
                                binding->assigned = true;
                                manager->projectSaved = false;
                            }
                        }
                        else if (decl.typeName == "string")
                        {
                            char buf[128];
                            strncpy_s(buf, sizeof(buf), binding->valueStr.c_str(), _TRUNCATE);
                            buf[sizeof(buf) - 1] = '\0';
                            if (ImGui::InputText("##scvar", buf, sizeof(buf)))
                            {
                                binding->valueStr = buf;
                                binding->assigned = true;
                                manager->projectSaved = false;
                            }
                        }
                        else if (decl.typeName == "cinematic")
                        {
                            // Cinematic asset reference. Clicking always opens
                            // the project-asset picker; a .cinematic dragged from
                            // the Project panel can also be dropped here.
                            std::string caption = "(None)";
                            if (!binding->valueStr.empty())
                                caption = fs::path(binding->valueStr).filename().string();

                            if (ImGui::Button((caption + "##scvar").c_str(), ImVec2(-FLT_MIN, 0.0f)))
                            {
                                s_cinePickerRequest = true;
                                s_cineScriptUuid    = s.uuid;
                                s_cineVarName       = decl.name;
                                s_cineSelected      = binding->valueStr;
                                s_cineSearch[0]     = '\0';
                            }
                            if (ImGui::IsItemHovered())
                                ImGui::SetTooltip(
                                    "Click to choose a .cinematic asset from the project");

                            if (ImGui::BeginDragDropTarget())
                            {
                                if (const ImGuiPayload *pl = ImGui::AcceptDragDropPayload(
                                        "PROJECT_ASSET", ImGuiDragDropFlags_AcceptBeforeDelivery))
                                {
                                    if (pl->IsDelivery())
                                    {
                                        std::string dropped((const char *)pl->Data);
                                        auto nl = dropped.find('\n');
                                        if (nl != std::string::npos)
                                            dropped = dropped.substr(0, nl);
                                        auto fit = manager->fileMap.find(dropped);
                                        if (fit != manager->fileMap.end() &&
                                            fit->second.type == "cinematic")
                                        {
                                            binding->valueStr = cinematicStoredPath(
                                                manager, fit->second.path);
                                            binding->assigned = true;
                                            manager->projectSaved = false;
                                        }
                                    }
                                }
                                ImGui::EndDragDropTarget();
                            }
                        }
                        else if (decl.typeName.rfind("kUi", 0) == 0 &&
                                 !decl.typeName.empty() && decl.typeName.back() == '@')
                        {
                            // UI widget handle: bind the scene object that displays
                            // a .ui layout (stored in valueStr) plus the widget id
                            // inside it (stored in valueFloat[0]).
                            const std::string objUuid = binding->valueStr;
                            std::string objLabel = "(select UI object)";
                            if (kObject *uiObj = manager->findObjectByUuid(objUuid))
                                objLabel = uiObj->getName();

                            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 24.0f);
                            if (ImGui::BeginCombo("##uiobj", objLabel.c_str()))
                            {
                                for (const auto &kv : manager->getObjectUiAssets())
                                {
                                    kObject *o = manager->findObjectByUuid(kv.first);
                                    if (!o)
                                        continue;
                                    const bool sel = (kv.first == binding->valueStr);
                                    if (ImGui::Selectable(o->getName().c_str(), sel))
                                    {
                                        binding->valueStr = kv.first;
                                        binding->assigned = true;
                                        manager->projectSaved = false;
                                    }
                                    if (sel)
                                        ImGui::SetItemDefaultFocus();
                                }
                                ImGui::EndCombo();
                            }

                            // Widget picker: list the selected object's .ui widgets
                            // so the user picks by name instead of typing an id.
                            if (kObject *uiObj = manager->findObjectByUuid(objUuid))
                            {
                                const kString assetUuid = manager->getObjectUiAsset(uiObj->getUuid());
                                auto layout = manager->getGuiLayoutForAsset(assetUuid);
                                const int wid = (int)binding->valueFloat[0];

                                std::string wLabel = "(select widget)";
                                if (layout)
                                {
                                    for (const auto &w : layout->widgets)
                                    {
                                        if (w.id == wid)
                                        {
                                            wLabel = w.name + "  #" + std::to_string(w.id);
                                            break;
                                        }
                                    }
                                }

                                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 24.0f);
                                if (ImGui::BeginCombo("##uiwidget", wLabel.c_str()))
                                {
                                    if (layout)
                                    {
                                        for (const auto &w : layout->widgets)
                                        {
                                            const bool sel = (w.id == wid);
                                            const std::string label =
                                                w.name + "  #" + std::to_string(w.id) +
                                                "  (" + guiWidgetTypeName(w.type) + ")";
                                            if (ImGui::Selectable(label.c_str(), sel))
                                            {
                                                binding->valueFloat[0] = (float)w.id;
                                                binding->assigned = true;
                                                manager->projectSaved = false;
                                            }
                                            if (sel)
                                                ImGui::SetItemDefaultFocus();
                                        }
                                    }
                                    ImGui::EndCombo();
                                }
                            }
                            else
                            {
                                ImGui::TextDisabled("Pick a UI object first");
                            }
                        }
                        else
                        {
                            // Handle types: a read-only field the user links by
                            // dragging a scene object from the Hierarchy panel
                            // onto it. The dropped object is validated against the
                            // variable's handle type before linking — no per-frame
                            // full-scene traversal is needed (findObjectByUuid uses
                            // the hierarchy's objectMap fast path).
                            std::string linkedName = "(None)";
                            if (!binding->valueStr.empty())
                            {
                                if (kObject *linked = manager->findObjectByUuid(binding->valueStr))
                                    linkedName = linked->getName();
                            }

                            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 24.0f);
                            char linkBuf[256];
                            strncpy_s(linkBuf, sizeof(linkBuf), linkedName.c_str(), _TRUNCATE);
                            linkBuf[sizeof(linkBuf) - 1] = '\0';
                            ImGui::InputText("##scobj", linkBuf, sizeof(linkBuf),
                                             ImGuiInputTextFlags_ReadOnly);

                            // Drag an object from the Hierarchy panel here to link it.
                            if (ImGui::BeginDragDropTarget())
                            {
                                const ImGuiPayload *payload = ImGui::AcceptDragDropPayload(
                                    "SCENE_OBJECT", ImGuiDragDropFlags_AcceptBeforeDelivery);
                                if (payload && payload->IsDelivery())
                                {
                                    std::string droppedUuid((const char *)payload->Data);
                                    kObject *dropped = manager->findObjectByUuid(droppedUuid);
                                    if (dropped && scriptHandleTypeMatches(dropped, decl.typeName))
                                    {
                                        binding->valueStr = droppedUuid;
                                        binding->assigned = true;
                                        manager->projectSaved = false;
                                    }
                                }
                                else if (payload && ImGui::IsItemHovered())
                                {
                                    std::string droppedUuid((const char *)payload->Data);
                                    kObject *dropped = manager->findObjectByUuid(droppedUuid);
                                    if (!dropped || !scriptHandleTypeMatches(dropped, decl.typeName))
                                        ImGui::SetTooltip("Object does not match this variable type");
                                }
                                ImGui::EndDragDropTarget();
                            }

                            ImGui::SameLine();
                            if (ImGui::SmallButton("x##clrscobj"))
                            {
                                binding->valueStr.clear();
                                binding->assigned = false;
                                manager->projectSaved = false;
                            }
                        }
                        ImGui::PopID();
                    }
                }

                ImGui::PopID();
            }
            if (!toRemove.empty())
            {
                obj->removeScript(toRemove);
                manager->projectSaved = false;
            }

            // --- Cinematic asset picker modal (shared by every slot) ---------
            if (s_cinePickerRequest)
            {
                ImGui::OpenPopup("Select Cinematic##cinepick");
                s_cinePickerRequest = false;
            }
            {
                ImVec2 center = ImGui::GetMainViewport()->GetCenter();
                ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
                ImGui::SetNextWindowSize(ImVec2(420, 460), ImGuiCond_Appearing);
                if (ImGui::BeginPopupModal("Select Cinematic##cinepick", nullptr))
                {
                    if (ImGui::IsWindowAppearing())
                        ImGui::SetKeyboardFocusHere();
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    ImGui::InputTextWithHint("##cinesearch", "Search...",
                                             s_cineSearch, sizeof(s_cineSearch));

                    std::string filter = s_cineSearch;
                    std::transform(filter.begin(), filter.end(), filter.begin(),
                                   [](unsigned char c) { return (char)std::tolower(c); });

                    // Project .cinematic assets, stored value + display label.
                    std::vector<std::pair<std::string, std::string>> items;
                    for (const auto &kv : manager->fileMap)
                    {
                        if (kv.second.type != "cinematic")
                            continue;
                        std::string value = cinematicStoredPath(manager, kv.second.path);
                        std::string label = fs::path(kv.second.path).filename().string();
                        if (!filter.empty())
                        {
                            std::string ln = label;
                            std::transform(ln.begin(), ln.end(), ln.begin(),
                                           [](unsigned char c) { return (char)std::tolower(c); });
                            if (ln.find(filter) == std::string::npos)
                                continue;
                        }
                        items.emplace_back(value, label);
                    }
                    std::sort(items.begin(), items.end(),
                              [](const auto &a, const auto &b) { return a.second < b.second; });

                    bool  doApply = false;
                    float footer  = ImGui::GetFrameHeightWithSpacing() +
                                    ImGui::GetStyle().WindowPadding.y;
                    ImGui::BeginChild("##cinelist", ImVec2(0, -footer), true);
                    if (ImGui::Selectable("(None)", s_cineSelected.empty()))
                        s_cineSelected.clear();
                    if (ImGui::IsItemHovered() &&
                        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        doApply = true;
                    for (size_t i = 0; i < items.size(); ++i)
                    {
                        ImGui::PushID((int)i);
                        bool sel = (items[i].first == s_cineSelected);
                        if (ImGui::Selectable(items[i].second.c_str(), sel))
                            s_cineSelected = items[i].first;
                        if (ImGui::IsItemHovered())
                        {
                            ImGui::SetTooltip("%s", items[i].first.c_str());
                            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                                doApply = true;
                        }
                        ImGui::PopID();
                    }
                    if (items.empty())
                        ImGui::TextDisabled("No .cinematic assets in the project");
                    ImGui::EndChild();

                    if (ImGui::Button("Select", ImVec2(120, 0)))
                        doApply = true;
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel", ImVec2(120, 0)))
                        ImGui::CloseCurrentPopup();

                    if (doApply)
                    {
                        const bool assigned = !s_cineSelected.empty();
                        for (auto &scr : scripts)
                        {
                            if (scr.uuid != s_cineScriptUuid)
                                continue;
                            for (auto &b : scr.variableBindings)
                            {
                                if (b.name != s_cineVarName)
                                    continue;
                                b.valueStr = assigned ? s_cineSelected : std::string();
                                b.assigned = assigned;
                                manager->projectSaved = false;
                                break;
                            }
                            break;
                        }
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::EndPopup();
                }
            }
        }
        gui->spacing();
    }

    // ── "Add" button ─────────────────────────────────────────────────────────
    // A single button opens a context menu offering "Animator" and "Script" so
    // the user can attach either component type. Each entry cascades into a
    // submenu listing the matching assets (.animator / .as / .logic).
    {
        gui->spacing();
        if (ImGui::Button("Add", ImVec2(-1, 0)))
            ImGui::OpenPopup("AddComponentPopup");

        if (ImGui::BeginPopup("AddComponentPopup"))
        {
            // ── Animator (submenu listing .animator assets) ──
            std::vector<std::string> animUuids;
            std::vector<std::string> animNames;
            for (const auto &kv : manager->fileMap)
            {
                if (kv.second.type == "animator")
                {
                    animUuids.push_back(kv.first);
                    animNames.push_back(fs::path(kv.second.path).stem().string());
                }
            }

            if (ImGui::BeginMenu("Animator"))
            {
                if (animUuids.empty())
                {
                    ImGui::TextDisabled("No .animator in Assets/");
                }
                else
                {
                    for (size_t i = 0; i < animUuids.size(); ++i)
                    {
                        if (ImGui::MenuItem(animNames[i].c_str()))
                        {
                            obj->setAnimatorRef(animUuids[i]);
                            manager->projectSaved = false;
                            manager->refreshWindowTitle();
                        }
                    }
                }
                ImGui::EndMenu();
            }

            // ── Script (submenu listing .as / .logic assets) ──
            auto entries = collectProjectScripts(manager);
            if (ImGui::BeginMenu("Script"))
            {
                if (entries.empty())
                {
                    ImGui::TextDisabled("No .as or .logic in Assets/");
                }
                else
                {
                    for (const auto &e : entries)
                    {
                        if (ImGui::MenuItem(e.displayName.c_str()))
                        {
                            kScript s;
                            s.uuid = generateUuid();
                            s.fileName = e.asPath.string();
                            s.isActive = true;
                            obj->addScript(s);
                            manager->projectSaved = false;
                        }
                    }
                }
                ImGui::EndMenu();
            }

            // ── Physics Shape (submenu adding a rigid body / character) ──
            // Adds a physics descriptor configured with the chosen collision
            // shape so the "Physics" section appears for fine-tuning. Picking
            // "Character Controller" enables the independent character
            // descriptor instead (its own section in the inspector).
            if (ImGui::BeginMenu("Physics Shape"))
            {
                auto addShape = [&](kPhysicsShapeType st)
                {
                    kPhysicsObjectDesc &desc = obj->getPhysicsDesc();
                    desc.shape.type = st;
                    // Mesh & Plane shapes are static-only in Jolt; force a
                    // static body so the runtime can actually build them.
                    if (st == kPhysicsShapeType::Mesh ||
                        st == kPhysicsShapeType::Plane)
                        desc.type = kPhysicsObjectType::Static;
                    obj->setHasPhysicsDesc(true);
                    manager->projectSaved = false;
                };

                if (ImGui::MenuItem("Sphere"))
                    addShape(kPhysicsShapeType::Sphere);
                if (ImGui::MenuItem("Box"))
                    addShape(kPhysicsShapeType::Box);
                if (ImGui::MenuItem("Capsule"))
                    addShape(kPhysicsShapeType::Capsule);
                if (ImGui::MenuItem("Cylinder"))
                    addShape(kPhysicsShapeType::Cylinder);
                if (ImGui::MenuItem("ConvexHull"))
                    addShape(kPhysicsShapeType::ConvexHull);
                if (ImGui::MenuItem("Mesh"))
                    addShape(kPhysicsShapeType::Mesh);
                if (ImGui::MenuItem("Plane"))
                    addShape(kPhysicsShapeType::Plane);

                ImGui::Separator();

                if (ImGui::MenuItem("Character Controller"))
                {
                    obj->setHasCharacterDesc(true);
                    manager->projectSaved = false;
                }

                ImGui::EndMenu();
            }

            ImGui::EndPopup();
        }
    }
}

// ---------------------------------------------------------------------------
// Scene section
// ---------------------------------------------------------------------------
static void drawSceneSection(kGuiManager *gui, kScene *scene, Manager *mgr)
{
    if (!sectionHeader(gui, "Scene", false))
        return;

    if (!beginPropTable(gui, "SceneTable"))
        return;

    // Ambient color
    {
        static kVec3 s_ambBefore;
        kVec3 amb = scene->getAmbientLightColor();
        float ambF[3] = {amb.r, amb.g, amb.b};
        propLabel(gui, "Ambient");
        if (propFieldColor3("##SceneAmbient", ambF))
            scene->setAmbientLightColor(kVec3(ambF[0], ambF[1], ambF[2]));
        if (gui->isItemActivated())
            s_ambBefore = amb;
        if (gui->isItemDeactivatedAfterEdit())
        {
            kVec3 after = scene->getAmbientLightColor();
            kVec3 before = s_ambBefore;
            kScene *cap = scene;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setAmbientLightColor(before); },
                [cap, after]()
                { cap->setAmbientLightColor(after); }));
        }
    }

    // Shadows toggle
    {
        bool shadows = scene->getShadowsEnabled();
        propLabel(gui, "Shadows");
        if (propFieldBool("##SceneShadows", &shadows))
        {
            bool before = !shadows;
            bool after = shadows;
            kScene *cap = scene;
            scene->setShadowsEnabled(shadows);
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setShadowsEnabled(before); },
                [cap, after]()
                { cap->setShadowsEnabled(after); }));
        }
    }

    // Shadow bias controls (only when shadows are enabled).
    if (scene->getShadowsEnabled())
    {
        static float s_shadowBiasBefore = 0.0f;
        float bias = scene->getShadowBias();
        float biasPreEdit = bias;
        propLabel(gui, "Shadow Bias");
        if (propFieldFloat("##ShadowBias", &bias, 0.0001f, 0.0f, 0.05f, "%.5f"))
            scene->setShadowBias(bias);
        if (gui->isItemActivated())
            s_shadowBiasBefore = biasPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = scene->getShadowBias();
            float before = s_shadowBiasBefore;
            kScene *cap = scene;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setShadowBias(before); },
                [cap, after]()
                { cap->setShadowBias(after); }));
        }

        static float s_shadowNBiasBefore = 0.0f;
        float nbias = scene->getShadowNormalBias();
        float nbiasPreEdit = nbias;
        propLabel(gui, "Shadow N.Bias");
        if (propFieldFloat("##ShadowNBias", &nbias, 0.0005f, 0.0f, 0.1f, "%.5f"))
            scene->setShadowNormalBias(nbias);
        if (gui->isItemActivated())
            s_shadowNBiasBefore = nbiasPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = scene->getShadowNormalBias();
            float before = s_shadowNBiasBefore;
            kScene *cap = scene;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setShadowNormalBias(before); },
                [cap, after]()
                { cap->setShadowNormalBias(after); }));
        }

        // Shadow normal offset — receiver push along its normal, in shadow-map
        // texels. Removes contact acne without the peter-panning of a pure bias.
        static float s_normalOffsetBefore = 0.0f;
        float noff = scene->getShadowNormalOffset();
        float noffPreEdit = noff;
        propLabel(gui, "Shadow N.Offset");
        if (propFieldFloat("##ShadowNormalOffset", &noff, 0.05f, 0.0f, 5.0f, "%.2f"))
            scene->setShadowNormalOffset(noff);
        if (gui->isItemActivated())
            s_normalOffsetBefore = noffPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = scene->getShadowNormalOffset();
            float before = s_normalOffsetBefore;
            kScene *cap = scene;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setShadowNormalOffset(before); },
                [cap, after]()
                { cap->setShadowNormalOffset(after); }));
        }

        // Shadow map resolution — combo of standard sizes. Bigger = sharper
        // shadow but more VRAM (size² × cascadeCount × depth bpp).
        propLabel(gui, "Shadow Res");
        const char *resItems[] = {"512", "1024", "2048", "4096"};
        const int resValues[] = {512, 1024, 2048, 4096};
        int curRes = scene->getShadowMapResolution();
        int resIdx = 2; // default to 2048
        for (int i = 0; i < 4; ++i)
            if (resValues[i] == curRes)
            {
                resIdx = i;
                break;
            }
        if (ImGui::Combo("##ShadowRes", &resIdx, resItems, IM_ARRAYSIZE(resItems)))
        {
            int before = curRes;
            int after = resValues[resIdx];
            kScene *cap = scene;
            scene->setShadowMapResolution(after);
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setShadowMapResolution(before); },
                [cap, after]()
                { cap->setShadowMapResolution(after); }));
        }

        // Shadow softness — PCF tap spacing in texels. 0 = hard, ~3 = very soft.
        static float s_softnessBefore = 0.0f;
        float soft = scene->getShadowSoftness();
        float softPreEdit = soft;
        propLabel(gui, "Shadow Softness");
        if (propFieldFloat("##ShadowSoftness", &soft, 0.05f, 0.0f, 5.0f, "%.2f"))
            scene->setShadowSoftness(soft);
        if (gui->isItemActivated())
            s_softnessBefore = softPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = scene->getShadowSoftness();
            float before = s_softnessBefore;
            kScene *cap = scene;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setShadowSoftness(before); },
                [cap, after]()
                { cap->setShadowSoftness(after); }));
        }
    }

    // Skybox ambient toggle
    {
        bool enabled = scene->getSkyboxAmbientEnabled();
        propLabel(gui, "Sky Ambient");
        if (propFieldBool("##SkyAmbient", &enabled))
        {
            bool before = !enabled;
            bool after = enabled;
            kScene *cap = scene;
            scene->setSkyboxAmbientEnabled(enabled);
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setSkyboxAmbientEnabled(before); },
                [cap, after]()
                { cap->setSkyboxAmbientEnabled(after); }));
        }
    }

    // Skybox ambient strength (only when enabled)
    if (scene->getSkyboxAmbientEnabled())
    {
        static float s_skyStrBefore = 0.0f;
        float str = scene->getSkyboxAmbientStrength();
        float strPreEdit = str;
        propLabel(gui, "Sky Strength");
        if (propFieldFloat("##SkyStrength", &str, 0.01f, 0.0f, 5.0f))
            scene->setSkyboxAmbientStrength(str);
        if (gui->isItemActivated())
            s_skyStrBefore = strPreEdit;
        if (gui->isItemDeactivatedAfterEdit())
        {
            float after = scene->getSkyboxAmbientStrength();
            float before = s_skyStrBefore;
            kScene *cap = scene;
            mgr->undoRedo.push(std::make_unique<PropertyCommand>(
                [cap, before]()
                { cap->setSkyboxAmbientStrength(before); },
                [cap, after]()
                { cap->setSkyboxAmbientStrength(after); }));
        }
    }

    propTableEnd(gui);

    // Skybox controls — for now just a "use the bundled default" button.
    // Future: pick a custom cubemap asset here.
    gui->spacing();
    if (ImGui::Button("Apply Default Skybox"))
        mgr->applyDefaultSkybox(scene);
}

// ---------------------------------------------------------------------------
// Project asset section
// ---------------------------------------------------------------------------

static void drawAssetThumbnail(kGuiManager *gui, const PanelProject::SelectedProjectAsset &asset)
{
    if (asset.thumbnail != nullptr)
    {
        float avail = gui->getContentRegionAvail().x;
        float imgSize = std::min(avail, 128.0f);
        gui->setCursorPosX(gui->getCursorPosX() + (avail - imgSize) * 0.5f);
        ImGui::Image(asset.thumbnail, ImVec2(imgSize, imgSize));
        gui->spacing();
    }
}

static void drawAudioAssetPreview(kGuiManager *gui, const PanelProject::SelectedProjectAsset &asset, Manager *mgr)
{
    drawAssetThumbnail(gui, asset);

    gui->spacing();
    gui->separator();
    gui->spacing();

    // File info
    if (!gui->collapsingHeader("Audio", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    if (!beginPropTable(gui, "AudioTable"))
        return;

    propLabel(gui, "Name");
    gui->beginDisabled(true);
    char nameBuf[256];
    strncpy_s(nameBuf, sizeof(nameBuf), asset.name.c_str(), _TRUNCATE);
    ImGui::InputText("##AudFileName", nameBuf, sizeof(nameBuf));
    gui->endDisabled();

    propLabel(gui, "UUID");
    gui->beginDisabled(true);
    char uuidBuf[64];
    strncpy_s(uuidBuf, sizeof(uuidBuf), asset.uuid.c_str(), _TRUNCATE);
    ImGui::InputText("##AudUuid", uuidBuf, sizeof(uuidBuf));
    gui->endDisabled();

    propTableEnd(gui);

    gui->spacing();

    // Play / Stop toggle button
    bool isPlaying = mgr->isAudioPreviewPlaying() &&
                     (mgr->audioPreviewAssetUuid == asset.uuid ||
                      mgr->audioPreviewSourceUuid == asset.uuid);
    const char *label = isPlaying ? "Stop" : "Play";

    if (isPlaying)
    {
        gui->pushStyleColor(ImGuiCol_Button, kVec4(0.86f, 0.24f, 0.24f, 1.00f));
        gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.69f, 0.19f, 0.19f, 1.00f));
    }
    else
    {
        gui->pushStyleColor(ImGuiCol_Button, kVec4(0.26f, 0.59f, 0.98f, 1.00f));
        gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.26f, 0.59f, 0.98f, 0.85f));
    }

    if (ImGui::Button(label, ImVec2(ImGui::GetContentRegionAvail().x, 0)))
    {
        if (isPlaying)
        {
            mgr->stopAudioPreview();
        }
        else
        {
            mgr->startAudioPreviewByUuid(asset.uuid);
        }
    }

    gui->popStyleColor(2);
}

static void saveMetaJson(const fs::path &metaPath, const nlohmann::json &j)
{
    std::ofstream f(metaPath);
    if (f.is_open())
        f << j.dump(4);
}

static nlohmann::json loadMetaJson(const fs::path &metaPath)
{
    if (metaPath.empty())
        return nlohmann::json::object();
    try
    {
        if (!fs::exists(metaPath))
            return nlohmann::json::object();
        std::ifstream f(metaPath);
        if (!f.is_open())
            return nlohmann::json::object();
        return nlohmann::json::parse(f);
    }
    catch (...)
    {
        return nlohmann::json::object();
    }
}

// Mesh compression options
static const char *kMeshCompItems[] = {"None", "Low", "Medium", "High"};
// Tangent options
static const char *kTangentItems[] = {"Import", "Generate"};
// Animation compression options
static const char *kAnimCompItems[] = {"Off", "Keyframe Reduction", "Optimal"};

static void loadMeshSettings(const fs::path &metaPath,
                             float &scaleFactor, int &meshCompression, bool &generateCollider,
                             int &tangents, bool &generateLightmapUV, bool &importAnimation,
                             int &animCompression)
{
    auto j = loadMetaJson(metaPath);
    scaleFactor = j.value("scaleFactor", 1.0f);
    meshCompression = j.value("meshCompression", 0);
    generateCollider = j.value("generateCollider", false);
    tangents = j.value("tangents", 0);
    generateLightmapUV = j.value("generateLightmapUV", false);
    importAnimation = j.value("importAnimation", true);
    animCompression = j.value("animCompression", 0);
}

// --- Bone masks (partial-animation groups) ---------------------------------
// A named set of bones authored on the mesh. The explicit `bones` list is the
// source of truth (the runtime turns it into a kAnimationMask). The hierarchy
// tree edits it by whole subtrees; the body-part buttons add a region in one
// click. Legacy files that stored only a start/end range are expanded on load.
struct MaskGroupEdit
{
    std::string              name;      ///< Group name (unique per mesh).
    std::vector<std::string> bones;     ///< Explicit bone set (authoritative).
    // Read-only legacy fields, kept so files that only stored a range still load.
    std::string              startBone;
    std::string              endBone;
};

// Legacy helper: expands a start/end bone range over a flat, hierarchy-ordered
// bone list. Retained so old assets that only stored a range still load.
static std::vector<std::string> resolveBoneRange(const std::vector<std::string> &all,
                                                 const std::string &a, const std::string &b)
{
    std::vector<std::string> out;
    int ia = -1, ib = -1;
    for (int i = 0; i < (int)all.size(); ++i)
    {
        if (all[i] == a) ia = i;
        if (all[i] == b) ib = i;
    }
    if (ia < 0 && ib < 0)
        return out;
    if (ia < 0) ia = ib;
    if (ib < 0) ib = ia;

    const int lo = std::min(ia, ib);
    const int hi = std::max(ia, ib);
    for (int i = lo; i <= hi; ++i)
        out.push_back(all[i]);
    return out;
}

static void loadMaskGroups(const fs::path &metaPath, std::vector<MaskGroupEdit> &groups)
{
    groups.clear();
    auto j = loadMetaJson(metaPath);
    if (!j.contains("boneMasks") || !j["boneMasks"].is_array())
        return;

    for (const auto &g : j["boneMasks"])
    {
        MaskGroupEdit e;
        e.name      = g.value("name", std::string());
        e.startBone = g.value("startBone", std::string());
        e.endBone   = g.value("endBone", std::string());
        if (g.contains("bones") && g["bones"].is_array())
            for (const auto &b : g["bones"])
                if (b.is_string())
                    e.bones.push_back(b.get<std::string>());
        groups.push_back(std::move(e));
    }
}

// Flatten a BoneTree into a parent-before-child name list (hierarchy order).
static std::vector<std::string> flattenBoneTree(const BoneTree &tree)
{
    std::vector<std::string> out;
    std::function<void(int)> walk = [&](int idx)
    {
        if (idx < 0 || idx >= (int)tree.nodes.size())
            return;
        out.push_back(tree.nodes[idx].name);
        for (int c : tree.nodes[idx].children)
            walk(c);
    };
    for (int r : tree.roots)
        walk(r);
    return out;
}

static std::string toLowerCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

// Draws a tri-state checkbox (all / partial / none). Returns true when clicked.
static bool triStateCheckbox(const char *id, bool all, bool partial)
{
    ImGui::PushID(id);
    const float  s   = ImGui::GetFrameHeight();
    const ImVec2 p   = ImGui::GetCursorScreenPos();
    const bool   hit = ImGui::InvisibleButton("##hit", ImVec2(s, s));

    ImDrawList  *dl  = ImGui::GetWindowDrawList();
    const float  pad = 2.0f;
    const ImVec2 a(p.x + pad, p.y + pad);
    const ImVec2 b(p.x + s - pad, p.y + s - pad);
    const ImU32  bg  = ImGui::GetColorU32(ImGuiCol_FrameBg);
    const ImU32  bd  = ImGui::GetColorU32(ImGuiCol_Border);
    const ImU32  fg  = ImGui::GetColorU32(ImGuiCol_CheckMark);

    dl->AddRectFilled(a, b, bg, 2.0f);
    dl->AddRect(a, b, bd, 2.0f);

    const float w = b.x - a.x, h = b.y - a.y;
    if (all)
    {
        dl->AddLine({ a.x + w * 0.18f, a.y + h * 0.52f },
                    { a.x + w * 0.43f, a.y + h * 0.78f }, fg, 2.0f);
        dl->AddLine({ a.x + w * 0.43f, a.y + h * 0.78f },
                    { a.x + w * 0.84f, a.y + h * 0.22f }, fg, 2.0f);
    }
    else if (partial)
    {
        dl->AddLine({ a.x + w * 0.22f, a.y + h * 0.5f },
                    { a.x + w * 0.78f, a.y + h * 0.5f }, fg, 2.0f);
    }

    ImGui::PopID();
    return hit;
}

// Adds/removes every bone classified into one of @p parts (side-aware, so
// "both arms" / "both legs" is a single call).
static void applyBodyParts(std::unordered_set<std::string> &sel,
                           const std::vector<std::string> &flatNames,
                           std::initializer_list<kAvatarBodyPart> parts, bool add)
{
    for (const auto &n : flatNames)
    {
        const kAvatarBodyPart p = kAnimationMask::classifyBone(n);
        bool match = false;
        for (kAvatarBodyPart want : parts)
            if (p == want) { match = true; break; }
        if (!match)
            continue;
        if (add) sel.insert(n);
        else     sel.erase(n);
    }
}

/// @brief Draws the Bone Masks editor. Returns true when anything changed.
static bool drawBoneMaskGroups(kGuiManager *gui, std::vector<MaskGroupEdit> &groups,
                               const BoneTree &tree)
{
    (void)gui;
    bool         changed = false;
    static char  search[128] = { 0 };

    ImGui::Spacing();
    ImGui::TextUnformatted("Bone Masks");
    ImGui::Separator();
    ImGui::TextWrapped(
        "Group bones into named masks (e.g. UpperBody). Tick bones in the "
        "hierarchy (a parent toggles its whole subtree) or use the body-part "
        "buttons - both limbs at once. Animator states then weight how strongly "
        "they drive a group.");

    if (tree.empty())
    {
        ImGui::TextDisabled("No bones found (import a skinned model first).");
        return false;
    }

    const std::vector<std::string> flatNames = flattenBoneTree(tree);
    const int                      n         = (int)tree.nodes.size();

    int removeIdx = -1;
    for (int gi = 0; gi < (int)groups.size(); ++gi)
    {
        MaskGroupEdit &g = groups[gi];
        ImGui::PushID(gi);

        char nameBuf[128];
        strncpy_s(nameBuf, sizeof(nameBuf), g.name.c_str(), _TRUNCATE);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputTextWithHint("##maskname", "Group name", nameBuf, sizeof(nameBuf)))
        {
            g.name  = nameBuf;
            changed = true;
        }

        // Working selection set (the explicit bone set, edited in place).
        std::unordered_set<std::string> sel(g.bones.begin(), g.bones.end());

        // Per-node selection flags for the tri-state display.
        std::vector<char> nodeSel(n, 0);
        for (int i = 0; i < n; ++i)
            nodeSel[i] = sel.count(tree.nodes[i].name) ? 1 : 0;

        // --- Body-part quick-add -----------------------------------------
        ImGui::TextDisabled("Quick add:");
        ImGui::SameLine();
        if (ImGui::SmallButton("All"))
        {
            for (const auto &b : flatNames) sel.insert(b);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("None"))
        {
            sel.clear();
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Spine"))
        {
            applyBodyParts(sel, flatNames, { kAvatarBodyPart::Root, kAvatarBodyPart::Spine }, true);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Head"))
        {
            applyBodyParts(sel, flatNames, { kAvatarBodyPart::Head }, true);
            changed = true;
        }
        if (ImGui::SmallButton("Arms L+R"))
        {
            applyBodyParts(sel, flatNames, { kAvatarBodyPart::LeftArm, kAvatarBodyPart::RightArm }, true);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Hands L+R"))
        {
            applyBodyParts(sel, flatNames, { kAvatarBodyPart::LeftHand, kAvatarBodyPart::RightHand }, true);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Legs L+R"))
        {
            applyBodyParts(sel, flatNames, { kAvatarBodyPart::LeftLeg, kAvatarBodyPart::RightLeg }, true);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Feet L+R"))
        {
            applyBodyParts(sel, flatNames, { kAvatarBodyPart::LeftFoot, kAvatarBodyPart::RightFoot }, true);
            changed = true;
        }

        // --- Search ------------------------------------------------------
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##masksearch", "Search bones...", search, sizeof(search));
        const std::string filter = toLowerCopy(search);

        // --- Selection roll-up helpers -----------------------------------
        auto subtreeAll = [&](auto &&self, int idx) -> bool
        {
            if (!nodeSel[idx]) return false;
            for (int c : tree.nodes[idx].children)
                if (!self(self, c)) return false;
            return true;
        };
        auto subtreeAny = [&](auto &&self, int idx) -> bool
        {
            if (nodeSel[idx]) return true;
            for (int c : tree.nodes[idx].children)
                if (self(self, c)) return true;
            return false;
        };
        auto setSubtree = [&](auto &&self, int idx, bool on) -> void
        {
            if (on) sel.insert(tree.nodes[idx].name);
            else    sel.erase(tree.nodes[idx].name);
            nodeSel[idx] = on ? 1 : 0;
            for (int c : tree.nodes[idx].children)
                self(self, c, on);
        };

        ImGui::BeginChild("##bonetree", ImVec2(-FLT_MIN, 190.0f), true);

        if (!filter.empty())
        {
            // Flat filtered list: only bones whose name matches the search.
            bool anyMatch = false;
            for (int i = 0; i < n; ++i)
            {
                if (toLowerCopy(tree.nodes[i].name).find(filter) == std::string::npos)
                    continue;
                anyMatch = true;
                ImGui::PushID(i);
                bool on = nodeSel[i] != 0;
                if (propFieldBool(tree.nodes[i].name.c_str(), &on))
                {
                    if (on) sel.insert(tree.nodes[i].name);
                    else    sel.erase(tree.nodes[i].name);
                    nodeSel[i] = on ? 1 : 0;
                    changed = true;
                }
                ImGui::PopID();
            }
            if (!anyMatch)
                ImGui::TextDisabled("No bones match the search.");
        }
        else
        {
            // Hierarchy tree with tri-state parent checkboxes.
            std::function<void(int)> drawNode = [&](int idx)
            {
                const BoneTreeNode &node = tree.nodes[idx];
                const bool all = subtreeAll(subtreeAll, idx);
                const bool any = subtreeAny(subtreeAny, idx);

                ImGui::PushID(idx);
                if (triStateCheckbox("##chk", all, any))
                {
                    setSubtree(setSubtree, idx, !all);
                    changed = true;
                }
                ImGui::SameLine();

                if (node.children.empty())
                {
                    ImGui::TextUnformatted(node.name.c_str());
                }
                else if (ImGui::TreeNodeEx("##node", ImGuiTreeNodeFlags_None,
                                           "%s", node.name.c_str()))
                {
                    for (int c : node.children)
                        drawNode(c);
                    ImGui::TreePop();
                }
                ImGui::PopID();
            };
            for (int r : tree.roots)
                drawNode(r);
        }
        ImGui::EndChild();

        // Normalise back to hierarchy order (unknown-but-selected bones kept).
        std::vector<std::string> ordered;
        for (const auto &nm : flatNames)
            if (sel.count(nm))
                ordered.push_back(nm);
        for (const auto &nm : g.bones)
            if (sel.count(nm) &&
                std::find(ordered.begin(), ordered.end(), nm) == ordered.end())
                ordered.push_back(nm);

        bool sameSet = (ordered.size() == g.bones.size());
        if (sameSet)
            for (const auto &b : ordered)
                if (std::find(g.bones.begin(), g.bones.end(), b) == g.bones.end())
                { sameSet = false; break; }

        g.bones = std::move(ordered);
        if (!sameSet)
            changed = true;

        ImGui::TextDisabled("%d bone(s) selected", (int)g.bones.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove Group"))
            removeIdx = gi;

        ImGui::Separator();
        ImGui::PopID();
    }

    if (removeIdx >= 0)
    {
        groups.erase(groups.begin() + removeIdx);
        changed = true;
    }

    if (ImGui::Button("Add Group", ImVec2(-FLT_MIN, 0)))
    {
        MaskGroupEdit e;
        e.name = "NewGroup";
        groups.push_back(std::move(e));
        changed = true;
    }

    return changed;
}

static void drawMeshImportSettings(kGuiManager *gui, const PanelProject::SelectedProjectAsset &asset, Manager *mgr)
{
    static kString lastUuid;
    static float scaleFactor = 1.0f;
    static int meshCompression = 0;
    static bool generateCollider = false;
    static int tangents = 0;
    static bool generateLightmapUV = false;
    static bool importAnimation = true;
    static int animCompression = 0;
    static bool dirty = false;
    static std::vector<MaskGroupEdit> maskGroups;
    static BoneTree                   boneTree;

    // Instanced copies are read-only: they display the source mesh's import
    // settings but never edit or re-import anything themselves.
    const bool readOnly = (asset.fileType == "meshInstance");
    kString settingsUuid = asset.uuid;
    fs::path metaPath = asset.metaPath;
    if (readOnly && mgr)
    {
        kString resolved = mgr->getMeshInstanceSourceUuid(asset.uuid);
        if (!resolved.empty())
        {
            settingsUuid = resolved;
            metaPath = mgr->projectPath / "Library" / "Metadata" / (resolved + ".json");
        }
    }

    // Track both the selected asset and its resolved source, so switching
    // between a mesh and one of its instances always reloads the right data.
    const kString settingsKey = asset.uuid + "|" + settingsUuid;
    if (settingsKey != lastUuid)
    {
        lastUuid = settingsKey;
        dirty = false;
        loadMeshSettings(metaPath, scaleFactor, meshCompression, generateCollider, tangents, generateLightmapUV, importAnimation, animCompression);
        loadMaskGroups(metaPath, maskGroups);

        // Bone hierarchy for the checkbox tree, read from the source model.
        boneTree = BoneTree{};
        if (mgr)
        {
            auto fit = mgr->fileMap.find(settingsUuid);
            if (fit != mgr->fileMap.end())
                boneTree = getMeshBoneTree(mgr->projectPath / "Assets" / fit->second.path);
        }

        // Back-compat: expand legacy start/end ranges into the explicit set.
        if (!boneTree.empty())
        {
            const std::vector<std::string> names = flattenBoneTree(boneTree);
            for (auto &g : maskGroups)
                if (g.bones.empty() && (!g.startBone.empty() || !g.endBone.empty()))
                    g.bones = resolveBoneRange(names, g.startBone, g.endBone);
        }
    }

    if (readOnly)
    {
        kString sourceName;
        if (mgr)
        {
            auto srcIt = mgr->fileMap.find(settingsUuid);
            if (srcIt != mgr->fileMap.end())
                sourceName = fs::path(srcIt->second.path).filename().string();
        }

        if (!sourceName.empty())
            ImGui::TextWrapped("This asset is an instanced copy. Its model and import settings are inherited from the source mesh \"%s\". Open that mesh to make changes.", sourceName.c_str());
        else
            ImGui::TextWrapped("This asset is an instanced copy. Its model and import settings are inherited from its source mesh. Open that mesh to make changes.");
        gui->spacing();
    }

    if (!gui->collapsingHeader("Import Settings", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    if (readOnly)
        gui->beginDisabled(true);

    if (!beginPropTable(gui, "MeshImportTable"))
    {
        if (readOnly)
            gui->endDisabled();
        return;
    }

    propLabel(gui, "Scale Factor");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##ScaleFactor", &scaleFactor, 0.001f, 0.0001f, 100.0f, "%.4f"))
        dirty = true;

    propLabel(gui, "Mesh Compression");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##MeshComp", &meshCompression, kMeshCompItems, IM_ARRAYSIZE(kMeshCompItems)))
        dirty = true;

    propLabel(gui, "Generate Collider");
    if (propFieldBool("##GenCollider", &generateCollider))
        dirty = true;

    propLabel(gui, "Tangents");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##Tangents", &tangents, kTangentItems, IM_ARRAYSIZE(kTangentItems)))
        dirty = true;

    propLabel(gui, "Generate Lightmap");
    if (propFieldBool("##LightmapUV", &generateLightmapUV))
        dirty = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Imports a second UV channel (TEXCOORD_1) for lightmap baking when the source mesh has none. Existing second UVs are preserved.");

    propLabel(gui, "Import Animation");
    if (propFieldBool("##ImportAnim", &importAnimation))
        dirty = true;

    propLabel(gui, "Anim Compression");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##AnimComp", &animCompression, kAnimCompItems, IM_ARRAYSIZE(kAnimCompItems)))
        dirty = true;

    propLabel(gui, "Material");
    if (ImGui::Button("Extract##Mat", ImVec2(-FLT_MIN, 0)))
    {
        // TODO: extract embedded materials from the mesh asset
    }

    propLabel(gui, "Texture");
    if (ImGui::Button("Extract##Tex", ImVec2(-FLT_MIN, 0)))
    {
        // TODO: extract embedded textures from the mesh asset
    }

    propTableEnd(gui);
    gui->spacing();

    // Partial-animation bone masks authored on this mesh.
    if (drawBoneMaskGroups(gui, maskGroups, boneTree))
        dirty = true;
    gui->spacing();

    bool wasDisabled = !dirty;
    if (wasDisabled)
        gui->beginDisabled(true);
    float btnW = (gui->getContentRegionAvail().x - 4.0f) * 0.5f;
    if (ImGui::Button("Apply##Mesh", ImVec2(btnW, 0)) && !metaPath.empty())
    {
        auto j = loadMetaJson(metaPath);
        j["scaleFactor"] = scaleFactor;
        j["meshCompression"] = meshCompression;
        j["generateCollider"] = generateCollider;
        j["tangents"] = tangents;
        j["generateLightmapUV"] = generateLightmapUV;
        j["importAnimation"] = importAnimation;
        j["animCompression"] = animCompression;

        // Bone masks (partial-animation groups) authored on this mesh.
        nlohmann::json masksArr = nlohmann::json::array();
        for (const auto &g : maskGroups)
        {
            nlohmann::json gj;
            gj["name"]  = g.name;
            gj["bones"] = g.bones;   // explicit set is authoritative
            masksArr.push_back(gj);
        }
        j["boneMasks"] = masksArr;

        saveMetaJson(metaPath, j);
        dirty = false;

        // Mirror the settings into Config/import_settings.json. That store is
        // committed with the project while Library/ is only a regenerable cache,
        // so this is what makes the settings survive a move through git.
        if (mgr && !settingsUuid.empty())
            mgr->publishImportSettings(settingsUuid, j);

        // Re-convert the source model into Library/ImportedAssets with these
        // settings (scale / tangents / animation) and refresh its thumbnail.
        if (mgr && !settingsUuid.empty())
            mgr->reimportMesh(settingsUuid);
    }
    gui->sameLine(0, 4.0f);
    if (ImGui::Button("Revert##Mesh", ImVec2(btnW, 0)))
    {
        loadMeshSettings(metaPath, scaleFactor, meshCompression, generateCollider,
                         tangents, generateLightmapUV, importAnimation, animCompression);
        loadMaskGroups(metaPath, maskGroups);
        dirty = false;
    }
    if (wasDisabled)
        gui->endDisabled();
    if (readOnly)
        gui->endDisabled();
}

// Image type options ("Normal Map" = index 3; treated as linear tangent-space data)
static const char *kImgTypeItems[] = {"Texture", "GUI", "Sprite", "Normal Map"};
// Max size options
static const char *kMaxSizeItems[] = {"32", "64", "128", "256", "512", "1024", "2048", "4096"};
// Compression options
static const char *kImgCompItems[] = {"None", "Low Quality", "Normal Quality", "High Quality"};
// Alpha source options
static const char *kAlphaSrcItems[] = {"None", "Input Alpha", "From Grayscale"};
// Wrap mode options
static const char *kWrapModeItems[] = {"Repeat", "Clamp", "Mirror"};
// Filter mode options
static const char *kFilterModeItems[] = {"Point", "Bilinear", "Trilinear"};
// Normal-map gradient filtering (grayscale -> normal)
static const char *kNormalFilterItems[] = {"Sharp", "Smooth"};
// Channel / colour-space options
static const char *kChannelItems[] = {"sRGB", "Linear Color", "Linear Grayscale"};

static constexpr int kImgTypeNormalMap = 3;

// Backing state for the image import-settings panel.
struct ImgImportState
{
    int imageType = 0;
    int maxSizeIndex = 5;
    int compression = 2;
    int alphaSource = 0;
    int channel = 0; ///< 0=sRGB, 1=Linear Color, 2=Linear Grayscale.
    bool generateMipmap = true;
    int wrapMode = 0;
    int filterMode = 1;
    bool flipVertical = false;
    // Normal-map-only
    bool flipGreen = false;
    bool fromGrayscale = false;
    float bumpiness = 1.0f;
    int normalFilter = 0;
};

static void loadImageSettings(const fs::path &metaPath, ImgImportState &s)
{
    auto j = loadMetaJson(metaPath);
    s.imageType = j.value("imageType", 0);
    s.maxSizeIndex = j.value("maxSizeIndex", 5);
    s.compression = j.value("compression", 2);
    s.alphaSource = j.value("alphaSource", 0);
    // Migrate the old boolean sRGB flag: true -> sRGB (0), false -> Linear Color (1).
    s.channel = j.value("channel", j.value("sRGB", true) ? 0 : 1);
    s.generateMipmap = j.value("generateMipmap", true);
    s.wrapMode = j.value("wrapMode", 0);
    s.filterMode = j.value("filterMode", 1);
    s.flipVertical = j.value("flipVertical", false);
    s.flipGreen = j.value("flipGreen", false);
    s.fromGrayscale = j.value("fromGrayscale", false);
    s.bumpiness = j.value("bumpiness", 1.0f);
    s.normalFilter = j.value("normalFilter", 0);
}

static void drawImageImportSettings(kGuiManager *gui, const PanelProject::SelectedProjectAsset &asset, Manager *mgr)
{
    static kString lastUuid;
    static ImgImportState s;
    static bool dirty = false;

    if (asset.uuid != lastUuid)
    {
        lastUuid = asset.uuid;
        dirty = false;
        loadImageSettings(asset.metaPath, s);
    }

    if (!gui->collapsingHeader("Import Settings", ImGuiTreeNodeFlags_DefaultOpen))
        return;
    if (!beginPropTable(gui, "ImageImportTable"))
        return;

    const bool isNormal = (s.imageType == kImgTypeNormalMap);

    propLabel(gui, "Image Type");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##ImgType", &s.imageType, kImgTypeItems, IM_ARRAYSIZE(kImgTypeItems)))
    {
        dirty = true;
        // Normal maps are linear data — default the Channel to Linear Color when
        // switching to Normal Map (the user can still override it).
        if (s.imageType == kImgTypeNormalMap && s.channel == 0)
            s.channel = 1;
    }

    // Normal-map-specific options.
    if (isNormal)
    {
        propLabel(gui, "Flip Green Channel");
        if (propFieldBool("##FlipGreen", &s.flipGreen))
            dirty = true;

        propLabel(gui, "Create From Grayscale");
        if (propFieldBool("##FromGray", &s.fromGrayscale))
            dirty = true;

        propLabel(gui, "Bumpiness");
        gui->setNextItemWidth(-FLT_MIN);
        if (!s.fromGrayscale)
            gui->beginDisabled(true);
        if (propFieldFloat("##Bumpiness", &s.bumpiness, 0.05f, 0.0f, 20.0f))
            dirty = true;
        if (!s.fromGrayscale)
            gui->endDisabled();

        propLabel(gui, "Filtering");
        gui->setNextItemWidth(-FLT_MIN);
        // Filtering only affects the grayscale->normal gradient, so it's inert
        // for an already-authored normal map.
        if (!s.fromGrayscale)
            gui->beginDisabled(true);
        if (ImGui::Combo("##NormalFilter", &s.normalFilter, kNormalFilterItems, IM_ARRAYSIZE(kNormalFilterItems)))
            dirty = true;
        if (!s.fromGrayscale)
            gui->endDisabled();
    }

    propLabel(gui, "Max Size");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##MaxSize", &s.maxSizeIndex, kMaxSizeItems, IM_ARRAYSIZE(kMaxSizeItems)))
        dirty = true;

    propLabel(gui, "Compression");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##ImgComp", &s.compression, kImgCompItems, IM_ARRAYSIZE(kImgCompItems)))
        dirty = true;

    // Alpha source doesn't apply to normal maps (no alpha channel).
    if (!isNormal)
    {
        propLabel(gui, "Alpha Source");
        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##AlphaSrc", &s.alphaSource, kAlphaSrcItems, IM_ARRAYSIZE(kAlphaSrcItems)))
            dirty = true;
    }

    propLabel(gui, "Channel");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##Channel", &s.channel, kChannelItems, IM_ARRAYSIZE(kChannelItems)))
        dirty = true;

    propLabel(gui, "Generate Mipmap");
    if (propFieldBool("##GenMipmap", &s.generateMipmap))
        dirty = true;

    propLabel(gui, "Flip Vertically");
    if (propFieldBool("##FlipVert", &s.flipVertical))
        dirty = true;

    propLabel(gui, "Wrap Mode");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##WrapMode", &s.wrapMode, kWrapModeItems, IM_ARRAYSIZE(kWrapModeItems)))
        dirty = true;

    propLabel(gui, "Filter Mode");
    gui->setNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##FilterMode", &s.filterMode, kFilterModeItems, IM_ARRAYSIZE(kFilterModeItems)))
        dirty = true;

    propTableEnd(gui);
    gui->spacing();

    bool wasDisabled = !dirty;
    if (wasDisabled)
        gui->beginDisabled(true);
    float btnW = (gui->getContentRegionAvail().x - 4.0f) * 0.5f;
    if (ImGui::Button("Apply##Image", ImVec2(btnW, 0)) && !asset.metaPath.empty())
    {
        auto j = loadMetaJson(asset.metaPath);
        j["imageType"] = s.imageType;
        j["maxSizeIndex"] = s.maxSizeIndex;
        j["compression"] = s.compression;
        j["alphaSource"] = s.alphaSource;
        j["channel"] = s.channel;
        j["sRGB"] = (s.channel == 0); // keep legacy flag in sync
        j["generateMipmap"] = s.generateMipmap;
        j["wrapMode"] = s.wrapMode;
        j["filterMode"] = s.filterMode;
        j["flipVertical"] = s.flipVertical;
        j["flipGreen"] = s.flipGreen;
        j["fromGrayscale"] = s.fromGrayscale;
        j["bumpiness"] = s.bumpiness;
        j["normalFilter"] = s.normalFilter;
        saveMetaJson(asset.metaPath, j);
        dirty = false;

        // Mirror the settings into Config/import_settings.json (committed with the
        // project) so they survive a move through git, where Library/ — and with
        // it the metadata just written above — may never be checked out again.
        if (mgr && !asset.uuid.empty())
            mgr->publishImportSettings(asset.uuid, j);

        // Re-process the source image into Library/ImportedAssets with these
        // settings, then reload it and refresh every material using it.
        if (mgr && !asset.uuid.empty())
            mgr->reimportTexture(asset.uuid);
    }
    gui->sameLine(0, 4.0f);
    if (ImGui::Button("Revert##Image", ImVec2(btnW, 0)))
    {
        loadImageSettings(asset.metaPath, s);
        dirty = false;
    }
    if (wasDisabled)
        gui->endDisabled();
}

// ---------------------------------------------------------------------------
// Audio import settings
// ---------------------------------------------------------------------------

// Backing state for the audio import-settings panel. Keys match the Library
// metadata written by the Apply button (and mirrored to the git-tracked store).
struct AudioImportState
{
    float cropStart = 0.0f;  ///< Seconds trimmed from the clip start.
    float cropEnd   = 0.0f;  ///< End of the kept region in seconds (0 = clip end).
    float fadeIn    = 0.0f;  ///< Fade-in duration in seconds.
    float fadeOut   = 0.0f;  ///< Fade-out duration in seconds.
    float volume    = 1.0f;  ///< Linear gain baked into the clip.
    float pitch     = 1.0f;  ///< Resampling pitch/speed multiplier.
    bool  normalize = false; ///< Normalize peak to full scale.
};

static void loadAudioSettings(const fs::path &metaPath, AudioImportState &s)
{
    auto j = loadMetaJson(metaPath);
    s.cropStart = j.value("cropStart", 0.0f);
    s.cropEnd   = j.value("cropEnd", 0.0f);
    s.fadeIn    = j.value("fadeIn", 0.0f);
    s.fadeOut   = j.value("fadeOut", 0.0f);
    s.volume    = j.value("volume", 1.0f);
    s.pitch     = j.value("pitch", 1.0f);
    s.normalize = j.value("normalize", false);
}

static void drawAudioImportSettings(kGuiManager *gui,
                                    const PanelProject::SelectedProjectAsset &asset,
                                    Manager *mgr)
{
    static kString lastUuid;
    static AudioImportState s;
    static bool dirty = false;

    if (asset.uuid != lastUuid)
    {
        lastUuid = asset.uuid;
        dirty = false;
        loadAudioSettings(asset.metaPath, s);
    }

    if (!gui->collapsingHeader("Import Settings", ImGuiTreeNodeFlags_DefaultOpen))
        return;
    if (!beginPropTable(gui, "AudioImportTable"))
        return;

    propLabel(gui, "Crop Start (s)");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##AudioCropStart", &s.cropStart, 0.01f, 0.0f, 3600.0f, "%.3f"))
        dirty = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Trims this many seconds from the beginning of the clip.");

    propLabel(gui, "Crop End (s)");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##AudioCropEnd", &s.cropEnd, 0.01f, 0.0f, 3600.0f, "%.3f"))
        dirty = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("End of the kept region in seconds. 0 keeps the clip to its end.");

    propLabel(gui, "Fade In (s)");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##AudioFadeIn", &s.fadeIn, 0.01f, 0.0f, 3600.0f, "%.3f"))
        dirty = true;

    propLabel(gui, "Fade Out (s)");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##AudioFadeOut", &s.fadeOut, 0.01f, 0.0f, 3600.0f, "%.3f"))
        dirty = true;

    propLabel(gui, "Volume");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##AudioVolume", &s.volume, 0.01f, 0.0f, 4.0f, "%.2f"))
        dirty = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Linear gain baked into the imported clip (1.0 = unchanged).");

    propLabel(gui, "Pitch");
    gui->setNextItemWidth(-FLT_MIN);
    if (propFieldFloat("##AudioPitch", &s.pitch, 0.01f, 0.25f, 4.0f, "%.2f"))
        dirty = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Resamples the clip: >1 raises pitch and shortens it, <1 lowers pitch and lengthens it.");

    propLabel(gui, "Normalize");
    if (propFieldBool("##AudioNormalize", &s.normalize))
        dirty = true;
    if (gui->isItemHovered())
        gui->setItemTooltip("Scales the clip so its loudest peak reaches full volume.");

    propTableEnd(gui);
    gui->spacing();

    bool wasDisabled = !dirty;
    if (wasDisabled)
        gui->beginDisabled(true);
    float btnW = (gui->getContentRegionAvail().x - 4.0f) * 0.5f;
    if (ImGui::Button("Apply##Audio", ImVec2(btnW, 0)) && !asset.metaPath.empty())
    {
        auto j = loadMetaJson(asset.metaPath);
        j["cropStart"] = s.cropStart;
        j["cropEnd"]   = s.cropEnd;
        j["fadeIn"]    = s.fadeIn;
        j["fadeOut"]   = s.fadeOut;
        j["volume"]    = s.volume;
        j["pitch"]     = s.pitch;
        j["normalize"] = s.normalize;
        saveMetaJson(asset.metaPath, j);
        dirty = false;

        // Mirror the settings into Config/import_settings.json (committed with the
        // project) so they survive a move through git, where Library/ may be lost.
        if (mgr && !asset.uuid.empty())
            mgr->publishImportSettings(asset.uuid, j);

        // Re-process the source audio into Library/ImportedAssets with these
        // settings (crop/fades/volume/pitch baked into the WAV).
        if (mgr && !asset.uuid.empty())
            mgr->reimportAudio(asset.uuid);
    }
    gui->sameLine(0, 4.0f);
    if (ImGui::Button("Revert##Audio", ImVec2(btnW, 0)))
    {
        loadAudioSettings(asset.metaPath, s);
        dirty = false;
    }
    if (wasDisabled)
        gui->endDisabled();
}

// ---------------------------------------------------------------------------
// Material inspector
// ---------------------------------------------------------------------------

static void loadMaterialJson(const fs::path &srcPath, nlohmann::json &out)
{
    if (srcPath.empty() || !fs::exists(srcPath))
    {
        out = nlohmann::json::object();
        return;
    }
    try
    {
        std::ifstream f(srcPath);
        if (f.is_open())
            f >> out;
        else
            out = nlohmann::json::object();
    }
    catch (...)
    {
        out = nlohmann::json::object();
    }
}

static void saveMaterialJson(const fs::path &srcPath, const nlohmann::json &j)
{
    std::ofstream f(srcPath);
    if (f.is_open())
        f << j.dump(4);
}

// Bring a pre-@var .mat (hardcoded top-level keys) into the new params format so
// the dynamic inspector shows its existing values. No-op if already migrated.
static void migrateLegacyMaterialJson(nlohmann::json &m)
{
    if (!m.is_object())
        return;

    // Bring pre-@var top-level keys into the params object first.
    if (!m.contains("params") || !m["params"].is_object())
    {
        nlohmann::json p = nlohmann::json::object();
        auto move = [&](const char *legacy, const char *var)
        {
            if (m.contains(legacy))
                p[var] = m[legacy];
        };
        move("diffuse", "material.diffuse");
        move("ambient", "material.ambient");
        move("specular", "material.specular");
        move("emissive", "material.emissive");
        move("emissive_power", "material.emissivePower");
        move("shininess", "material.shininess");
        move("metallic", "material.metallic");
        move("roughness", "material.roughness");
        move("glossiness", "material.glossiness");
        move("uv_tiling", "material.tiling");
        move("texture_albedo", "albedoMap");
        move("texture_normal", "normalMap");
        move("texture_metallic_roughness", "metalRoughAOMap");
        move("texture_specular", "specularMap");
        move("texture_glossiness", "glossinessMap");
        move("texture_emissive", "emissiveMap");
        m["params"] = p;
    }
    else if (m.contains("emissive") && !m["params"].contains("material.emissive"))
    {
        // Material already in @var format but saved before emissive colour.
        m["params"]["material.emissive"] = m["emissive"];
    }
    if (m.contains("emissive_power") && m["params"].is_object() &&
        !m["params"].contains("material.emissivePower"))
    {
        m["params"]["material.emissivePower"] = m["emissive_power"];
    }

    // The built-in PBR shader now uses one packed Metal/Rough/AO map
    // (R = AO, G = roughness, B = metallic) instead of the old separate
    // metallicRoughnessMap + aoMap pair. A glTF-style metallic/roughness map
    // already stores roughness in G and metallic in B, so adopt it for the
    // packed slot when the new key is empty; otherwise the single texture slot
    // shows up empty ("(None)") for existing materials and their metal/rough
    // detail is lost. Drop the obsolete keys so they can't be confused with
    // the packed slot.
    const bool builtinPbr =
        m.value("shader", std::string("")) == "PBR" &&
        m.value("shader_uuid", std::string("")).empty();
    if (builtinPbr && m["params"].is_object())
    {
        nlohmann::json &p = m["params"];
        const bool currentEmpty =
            !p.contains("metalRoughAOMap") || !p["metalRoughAOMap"].is_string() ||
            p["metalRoughAOMap"].get<std::string>().empty();
        if (currentEmpty && p.contains("metallicRoughnessMap") &&
            p["metallicRoughnessMap"].is_string() &&
            !p["metallicRoughnessMap"].get<std::string>().empty())
        {
            p["metalRoughAOMap"] = p["metallicRoughnessMap"];
        }
        p.erase("metallicRoughnessMap");
        p.erase("aoMap");
    }

    // Layered materials (terrain .mat) own tiling/rotation per layer. Map the
    // old material-wide values into every layer that does not have its own
    // value yet, then remove the obsolete global controls.
    if (!m.contains("layers") || !m["layers"].is_array())
        return;

    nlohmann::json &params = m["params"];
    auto readFloat = [&](const char *name, float fallback)
    {
        return (params.contains(name) && params[name].is_number())
                   ? params[name].get<float>()
                   : fallback;
    };

    bool  globalRotate = readFloat("u_RotateUV", 0.0f) > 0.5f;
    float globalAngle  = readFloat("u_UVRotation", 0.0f);
    float globalTiling = 16.0f;
    if (params.contains("material.tiling") && params["material.tiling"].is_array() &&
        !params["material.tiling"].empty())
        globalTiling = params["material.tiling"][0].get<float>();

    size_t index = 0;
    for (auto &layer : m["layers"])
    {
        ++index;
        if (!layer.is_object())
            continue;

        if (!layer.contains("tiling"))
        {
            float tiling = globalTiling;
            const std::string key = "u_Tiling[" + std::to_string(index - 1) + "]";
            if (params.contains(key) && params[key].is_number())
                tiling = params[key].get<float>();
            layer["tiling"] = tiling;
        }
        if (!layer.contains("uvOffset"))
            layer["uvOffset"] = {{"x", 0.0f}, {"y", 0.0f}};
        if (!layer.contains("rotateUV"))
            layer["rotateUV"] = globalRotate;
        if (!layer.contains("uvRotation"))
            layer["uvRotation"] = globalAngle;
    }

    params.erase("u_RotateUV");
    params.erase("u_UVRotation");
    params.erase("material.tiling");
}

void PanelInspector::drawMaterialInspector(const PanelProject::SelectedProjectAsset &asset)
{
    // Reload from file when selection changes
    if (asset.uuid != matInspUuid)
    {
        matInspUuid = asset.uuid;
        matInspDirty = false;
        fs::path srcPath;
        auto it = manager->fileMap.find(asset.uuid);
        if (it != manager->fileMap.end())
            srcPath = manager->projectPath / "Assets" / it->second.path;
        loadMaterialJson(srcPath, matInspJson);
        migrateLegacyMaterialJson(matInspJson);
        ++matInspVersion;
    }

    if (!gui->collapsingHeader("Material", ImGuiTreeNodeFlags_DefaultOpen))
        return;
    if (!beginPropTable(gui, "MatTable"))
        return;

    auto changed = [&]()
    { matInspDirty = true; ++matInspVersion; };

    const bool hasMaterialLayers =
        matInspJson.contains("layers") && matInspJson["layers"].is_array() &&
        !matInspJson["layers"].empty();

    // --- Shader (built-ins + hand-written raw shader assets) ---
    {
        propLabel(gui, "Shader");

        // Options: the four built-ins, then every raw .glsl/.hlsl shader asset.
        std::vector<std::string> labels = {"Unlit", "Phong", "PBR", "Terrain PBR", "Volume"};
        std::vector<std::string> uuids = {"", "", "", "", ""}; // built-ins have no asset UUID
        for (const auto &kv : manager->fileMap)
        {
            if (kv.second.type != "shader")
                continue;
            labels.push_back(fs::path(kv.second.path).stem().string());
            uuids.push_back(kv.first);
        }

        // Current selection: a referenced raw shader (by UUID) wins; else the
        // built-in name.
        std::string curUuid = matInspJson.value("shader_uuid", std::string(""));
        std::string curName = matInspJson.value("shader", std::string("Phong"));
        int selected = 1; // Phong
        if (!curUuid.empty())
        {
            for (size_t i = 0; i < uuids.size(); ++i)
                if (uuids[i] == curUuid)
                {
                    selected = (int)i;
                    break;
                }
        }
        else
        {
            for (size_t i = 0; i < labels.size() && i < 5; ++i)
                if (labels[i] == curName)
                {
                    selected = (int)i;
                    break;
                }
        }

        std::vector<const char *> ptrs;
        ptrs.reserve(labels.size());
        for (auto &l : labels)
            ptrs.push_back(l.c_str());

        gui->setNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##MatShader", &selected, ptrs.data(), (int)ptrs.size()))
        {
            if (uuids[selected].empty())
            {
                matInspJson["shader"] = labels[selected]; // built-in
                matInspJson["shader_uuid"] = "";
            }
            else
            {
                matInspJson["shader"] = "Custom";
                matInspJson["shader_uuid"] = uuids[selected]; // raw shader asset
            }
            changed();
        }
    }

    // --- Dynamic parameters, driven by the shader's `// @var` annotations ---
    {
        std::string src = manager->getMaterialShaderSource(matInspJson);
        std::vector<ShaderVar> vars = parseShaderVars(src);

        // Ensure a params object so writes land in the new (@var) format.
        if (!matInspJson.contains("params") || !matInspJson["params"].is_object())
            matInspJson["params"] = nlohmann::json::object();
        nlohmann::json &params = matInspJson["params"];

        // Texture-asset dropdown list — texture-type images only (imageType 0).
        bool hasSampler = false;
        bool hasVolumeSampler = false;
        bool texPickerVolumes = false;
        for (const ShaderVar &v : vars)
            if (v.type == "sampler2D" || v.type == "samplerCube" || v.type == "sampler3D")
            {
                hasSampler = true;
                if (v.type == "sampler3D")
                    hasVolumeSampler = true;
            }

        std::vector<std::string> texUuids = {""};
        std::vector<std::string> texNames = {"(None)"};
        std::vector<std::string> volUuids = {""};
        std::vector<std::string> volNames = {"(None)"};
        if (hasSampler)
        {
            // Collect first, then sort by display name (case-insensitive) so the
            // dropdown lists textures alphabetically; "(None)" stays at the top.
            std::vector<std::pair<std::string, std::string>> tex; // {name, uuid}
            for (const auto &kv : manager->fileMap)
            {
                if (kv.second.type != "image")
                    continue;
                int imgType = 0;
                fs::path mp = manager->projectPath / "Library" / "Metadata" / (kv.first + ".json");
                try
                {
                    std::ifstream mf(mp);
                    if (mf)
                    {
                        nlohmann::json mj;
                        mf >> mj;
                        imgType = mj.value("imageType", 0);
                    }
                }
                catch (...)
                {
                }
                // 0 = Texture, 3 = Normal Map (both used by materials); skip GUI/Sprite.
                if (imgType != 0 && imgType != 3)
                    continue;
                tex.emplace_back(fs::path(kv.second.path).stem().string(), kv.first);
            }
            std::sort(tex.begin(), tex.end(), [](const auto &a, const auto &b)
                      {
                const std::string &x = a.first, &y = b.first;
                return std::lexicographical_compare(
                    x.begin(), x.end(), y.begin(), y.end(),
                    [](unsigned char c1, unsigned char c2) { return std::tolower(c1) < std::tolower(c2); }); });
            for (auto &t : tex)
            {
                texNames.push_back(t.first);
                texUuids.push_back(t.second);
            }
        }
        if (hasVolumeSampler)
        {
            std::vector<std::pair<std::string, std::string>> vols;
            for (const auto &kv : manager->fileMap)
                if (kv.second.type == "volume")
                    vols.emplace_back(fs::path(kv.second.path).filename().string(), kv.first);
            std::sort(vols.begin(), vols.end(), [](const auto &a, const auto &b)
                      { return a.first < b.first; });
            for (auto &t : vols)
            {
                volNames.push_back(t.first);
                volUuids.push_back(t.second);
            }
        }

        if (vars.empty())
            gui->textDisabled("No @var parameters in shader");

        for (const ShaderVar &v : vars)
        {
            // Layered materials own their UV transform per layer; the generic
            // material-wide tiling/rotation controls are intentionally hidden.
            if (hasMaterialLayers &&
                (v.name == "material.tiling" || v.name == "u_RotateUV" ||
                 v.name == "u_UVRotation" || v.name.rfind("u_Tiling[", 0) == 0 ||
                 v.name.rfind("u_UVOffset", 0) == 0))
                continue;

            propLabel(gui, v.label.c_str());
            kString id = "##mp_" + v.name;

            if (v.type == "vec3" || v.type == "vec4")
            {
                int n = (v.type == "vec4") ? 4 : 3;
                float c[4] = {1, 1, 1, 1};
                if (v.name == "material.emissive")
                    c[0] = c[1] = c[2] = 0.0f;
                // Metallic/Roughness colour fallbacks default from the authored
                // scalar factors instead of white.
                if (!(params.contains(v.name) && params[v.name].is_array()) &&
                    (v.name == "material.metallicColor" || v.name == "material.roughnessColor"))
                {
                    float fallback = (v.name == "material.roughnessColor") ? 0.5f : 0.0f;
                    const char *scalarName = (v.name == "material.metallicColor")
                                                 ? "material.metallic"
                                                 : "material.roughness";
                    if (params.contains(scalarName) && params[scalarName].is_number())
                        fallback = params[scalarName].get<float>();
                    fallback = std::clamp(fallback, 0.0f, 1.0f);
                    c[0] = c[1] = c[2] = fallback;
                }
                if (params.contains(v.name) && params[v.name].is_array())
                    for (int i = 0; i < n && i < (int)params[v.name].size(); ++i)
                        c[i] = params[v.name][i];
                bool ch = (n == 4) ? propFieldColor4(id.c_str(), c) : propFieldColor3(id.c_str(), c);
                if (ch)
                {
                    if (n == 4)
                        params[v.name] = {c[0], c[1], c[2], c[3]};
                    else
                        params[v.name] = {c[0], c[1], c[2]};
                    changed();
                }
            }
            else if (v.type == "vec2")
            {
                float t[2] = {1, 1};
                if (params.contains(v.name) && params[v.name].is_array())
                    for (int i = 0; i < 2 && i < (int)params[v.name].size(); ++i)
                        t[i] = params[v.name][i];
                gui->setNextItemWidth(-FLT_MIN);
                if (propFieldVec2(id.c_str(), t, 0.01f))
                {
                    params[v.name] = {t[0], t[1]};
                    changed();
                }
            }
            else if (v.type == "float")
            {
                float fdef = (v.name == "material.shininess")       ? 32.0f
                             : (v.name == "material.roughness")     ? 0.5f
                             : (v.name == "material.glossiness")    ? 1.0f
                             : (v.name == "material.emissivePower") ? 1.0f
                             : (v.name == "density")                ? 2.0f
                             : (v.name == "threshold")              ? 0.05f
                             : (v.name == "windowMax")              ? 1.0f
                             : (v.name == "brightness")             ? 1.0f
                                                                    : 0.0f;
                float f = (params.contains(v.name) && params[v.name].is_number()) ? params[v.name].get<float>() : fdef;
                gui->setNextItemWidth(-FLT_MIN);
                if (propFieldFloat(id.c_str(), &f, 0.01f))
                {
                    params[v.name] = f;
                    changed();
                }
            }
            else if (v.type == "int")
            {
                int iv = (params.contains(v.name) && params[v.name].is_number())
                             ? params[v.name].get<int>()
                             : (v.name == "steps" ? 128 : 0);
                gui->setNextItemWidth(-FLT_MIN);
                if (propFieldInt(id.c_str(), &iv))
                {
                    params[v.name] = iv;
                    changed();
                }
            }
            else if (v.type == "bool")
            {
                bool b = (params.contains(v.name) && params[v.name].is_boolean()) ? params[v.name].get<bool>() : false;
                if (propFieldBool(id.c_str(), &b))
                {
                    params[v.name] = b;
                    changed();
                }
            }
            else if (v.type == "sampler2D" || v.type == "samplerCube" || v.type == "sampler3D")
            {
                const bool isVolume = (v.type == "sampler3D");
                const std::vector<std::string> &pickUuids = isVolume ? volUuids : texUuids;
                const std::vector<std::string> &pickNames = isVolume ? volNames : texNames;
                std::string cur = (params.contains(v.name) && params[v.name].is_string()) ? params[v.name].get<std::string>() : "";
                std::string caption = "(None)";
                for (size_t i = 0; i < pickUuids.size(); ++i)
                    if (pickUuids[i] == cur)
                    {
                        caption = pickNames[i];
                        break;
                    }

                // Button shows the current texture name; clicking opens the picker.
                gui->setNextItemWidth(-FLT_MIN);
                if (ImGui::Button((caption + id).c_str(), ImVec2(-FLT_MIN, 0)))
                {
                    texPickerParam = v.name;
                    texPickerSelected = cur;
                    texPickerVolumes = isVolume;
                    texPickerSearch[0] = '\0';
                    ImGui::OpenPopup("Select Texture##texpick");
                }
                if (ImGui::BeginDragDropTarget())
                {
                    if (const ImGuiPayload *pl = ImGui::AcceptDragDropPayload("PROJECT_ASSET"))
                    {
                        std::string dropped((const char *)pl->Data);
                        {
                            auto nl = dropped.find('\n');
                            if (nl != std::string::npos)
                                dropped = dropped.substr(0, nl);
                        }
                        auto fit = manager->fileMap.find(dropped);
                        const std::string wantedType = isVolume ? "volume" : "image";
                        if (fit != manager->fileMap.end() && fit->second.type == wantedType)
                        {
                            params[v.name] = dropped;
                            changed();
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
            }
            else
            {
                gui->textDisabled(("unsupported: " + v.type).c_str());
            }
        }

        // --- Texture picker modal (shared by every sampler slot) ------------
        {
            ImVec2 center = ImGui::GetMainViewport()->GetCenter();
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(440, 500), ImGuiCond_Appearing);
            if (ImGui::BeginPopupModal("Select Texture##texpick", nullptr))
            {
                // Search field.
                if (ImGui::IsWindowAppearing())
                    ImGui::SetKeyboardFocusHere();
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::InputTextWithHint("##texsearch", "Search...", texPickerSearch, sizeof(texPickerSearch));
                std::string filter = texPickerSearch;
                std::transform(filter.begin(), filter.end(), filter.begin(),
                               [](unsigned char c)
                               { return (char)std::tolower(c); });

                bool doApply = false;

                // Scrollable thumbnail grid; leave room for the buttons row.
                float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().WindowPadding.y;
                ImGui::BeginChild("##texgrid", ImVec2(0, -footer), true);
                {
                    const float thumb = 72.0f;
                    const float cellW = thumb + 12.0f;
                    const float cellH = thumb + ImGui::GetTextLineHeightWithSpacing() + 6.0f;
                    float availw = ImGui::GetContentRegionAvail().x;
                    int cols = std::max(1, (int)(availw / cellW));
                    int col = 0;
                    const std::vector<std::string> &pickUuids =
                        texPickerVolumes ? volUuids : texUuids;
                    const std::vector<std::string> &pickNames =
                        texPickerVolumes ? volNames : texNames;

                    for (size_t i = 0; i < pickUuids.size(); ++i)
                    {
                        // Filter by name (index 0 is "None" — always shown).
                        if (i > 0 && !filter.empty())
                        {
                            std::string ln = pickNames[i];
                            std::transform(ln.begin(), ln.end(), ln.begin(),
                                           [](unsigned char c)
                                           { return (char)std::tolower(c); });
                            if (ln.find(filter) == std::string::npos)
                                continue;
                        }

                        ImGui::PushID((int)i);
                        bool selected = (pickUuids[i] == texPickerSelected);
                        ImVec2 cur0 = ImGui::GetCursorScreenPos();

                        if (ImGui::Selectable("##cell", selected,
                                              ImGuiSelectableFlags_AllowDoubleClick, ImVec2(cellW - 4.0f, cellH)))
                        {
                            texPickerSelected = pickUuids[i];
                            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                                doApply = true;
                        }

                        // Thumbnail (None has no preview — a plain framed box).
                        ImDrawList *dl = ImGui::GetWindowDrawList();
                        float ix = cur0.x + (cellW - 4.0f - thumb) * 0.5f;
                        float iy = cur0.y + 3.0f;
                        if (i == 0)
                        {
                            dl->AddRect(ImVec2(ix, iy), ImVec2(ix + thumb, iy + thumb),
                                        IM_COL32(120, 120, 130, 180));
                        }
                        else
                        {
                            ImTextureRef img = getFileTypeIcon("image");
                            if (manager->panelProject)
                                img = manager->panelProject->getThumbnailIcon(pickUuids[i], img);
                            dl->AddImage(img, ImVec2(ix, iy), ImVec2(ix + thumb, iy + thumb));
                        }

                        // Centered, ellipsized name under the thumbnail.
                        std::string nm = fitTextWithEllipsisUtf8(gui, pickNames[i], cellW - 6.0f);
                        float tw = ImGui::CalcTextSize(nm.c_str()).x;
                        dl->AddText(ImVec2(cur0.x + (cellW - 4.0f - tw) * 0.5f, iy + thumb + 3.0f),
                                    ImGui::GetColorU32(ImGuiCol_Text), nm.c_str());

                        if (pickNames[i] != nm && ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", pickNames[i].c_str());

                        ImGui::PopID();
                        if (++col < cols)
                            ImGui::SameLine();
                        else
                            col = 0;
                    }
                }
                ImGui::EndChild();

                if (ImGui::Button("Select", ImVec2(120, 0)))
                    doApply = true;
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(120, 0)))
                    ImGui::CloseCurrentPopup();

                if (doApply)
                {
                    if (!texPickerParam.empty())
                    {
                        params[texPickerParam] = texPickerSelected;
                        changed();
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }
    }

    // --- Per-layer UV transforms ------------------------------------------
    if (hasMaterialLayers)
    {
        gui->separatorText("Material Layers");
        for (size_t li = 0; li < matInspJson["layers"].size(); ++li)
        {
            auto &layer = matInspJson["layers"][li];
            if (!layer.is_object())
                continue;

            std::string name = layer.value("name", std::string("Layer ") + std::to_string(li));
            const std::string nodeId = name + "##matLayer" + std::to_string(li);
            if (!ImGui::TreeNode(nodeId.c_str()))
                continue;

            float tiling = layer.value("tiling", 16.0f);
            gui->setNextItemWidth(-FLT_MIN);
            if (propFieldFloat("Tiling##layerUV", &tiling, 0.1f, 1.0f, 128.0f, "%.1f"))
            {
                layer["tiling"] = tiling;
                changed();
            }

            float ox = 0.0f, oy = 0.0f;
            if (layer.contains("uvOffset") && layer["uvOffset"].is_object())
            {
                ox = layer["uvOffset"].value("x", 0.0f);
                oy = layer["uvOffset"].value("y", 0.0f);
            }
            float offset[2] = {ox, oy};
            gui->setNextItemWidth(-FLT_MIN);
            if (propFieldVec2("UV Offset##layerUV", offset, 0.01f, -64.0f, 64.0f, "%.3f"))
            {
                layer["uvOffset"] = {{"x", offset[0]}, {"y", offset[1]}};
                changed();
            }

            bool rotateUV = layer.value("rotateUV", false);
            if (propFieldBool("Rotate UV##layerUV", &rotateUV))
            {
                layer["rotateUV"] = rotateUV;
                changed();
            }

            ImGui::BeginDisabled(!rotateUV);
            float rotationDeg = layer.value("uvRotation", 0.0f) * 57.29578f;
            gui->setNextItemWidth(-FLT_MIN);
            if (propFieldSliderFloat("UV Rotation##layerUV", &rotationDeg,
                                   0.0f, 360.0f, "%.1f deg"))
            {
                layer["uvRotation"] = rotationDeg * 3.14159265f / 180.0f;
                changed();
            }
            ImGui::EndDisabled();

            ImGui::TreePop();
        }
    }

    // --- Single Sided (material render state, not a shader uniform) ---
    {
        propLabel(gui, "Single Sided");
        bool v = matInspJson.value("single_sided", true);
        if (propFieldBool("##MatSingle", &v))
        {
            matInspJson["single_sided"] = v;
            changed();
        }
    }

    propTableEnd(gui);
    gui->spacing();

    bool wasDisabled = !matInspDirty;
    if (wasDisabled)
        gui->beginDisabled(true);
    float btnW = (gui->getContentRegionAvail().x - 4.0f) * 0.5f;
    if (ImGui::Button("Apply##Mat", ImVec2(btnW, 0)))
    {
        auto it = manager->fileMap.find(asset.uuid);
        if (it != manager->fileMap.end())
        {
            fs::path srcPath = manager->projectPath / "Assets" / it->second.path;
            saveMaterialJson(srcPath, matInspJson);
            matInspDirty = false;
            fs::path thumbPath = manager->projectPath / "Library" / "Thumbnails" / (asset.uuid + ".png");
            if (fs::exists(thumbPath))
                fs::remove(thumbPath);
            manager->checkAssetChange();
            // Rebuild runtime materials on scene objects that reference this
            // .mat so the edited settings show up immediately in the scene.
            manager->reapplyStoredMaterials();
            if (manager->panelProject)
            {
                manager->panelProject->pendingSelectUuid = asset.uuid;
                manager->panelProject->triggerRefresh();
            }
        }
    }
    gui->sameLine(0, 4.0f);
    if (ImGui::Button("Revert##Mat", ImVec2(btnW, 0)))
    {
        // Reload from file, broadcast new version so preview reverts too
        fs::path srcPath;
        auto it = manager->fileMap.find(asset.uuid);
        if (it != manager->fileMap.end())
            srcPath = manager->projectPath / "Assets" / it->second.path;
        loadMaterialJson(srcPath, matInspJson);
        migrateLegacyMaterialJson(matInspJson);
        matInspDirty = false;
        ++matInspVersion;
    }
    if (wasDisabled)
        gui->endDisabled();
}

// ===========================================================================
// Animation preview — driven through the shared ModelPreview widget so it
// matches the model/material viewers (same orbit, zoom, light and framing).
// ===========================================================================

void PanelInspector::drawAnimationPreview(const PanelProject::SelectedProjectAsset &asset)
{
    if (!animPreview)
    {
        animPreview = new ModelPreview(manager->getAssetManager());
        // Drive the clip and compute the skinned pose each frame before the
        // offscreen pass runs (ModelPreview::render invokes this).
        animPreview->onUpdate = [this](float dt)
        {
            if (animPreviewPlaying && animPreviewAnimator)
            {
                animPreviewFrame += dt * 30.0f * animPreviewSpeed;
                if (animPreviewFrame > (float)animPreviewEndFrame)
                {
                    if (animPreviewLoop)
                        animPreviewFrame = (float)animPreviewStartFrame;
                    else
                    {
                        animPreviewFrame  = (float)animPreviewEndFrame;
                        animPreviewPlaying = false;
                    }
                }
            }

            // Apply the current frame's pose whenever an animator exists. This
            // runs even when paused/stopped so pressing Stop snaps the mesh back
            // to the start frame instead of freezing on the last played pose.
            if (animPreviewAnimator && animPreviewAnimator->getCurrentAnimation())
            {
                // Convert frame count to animation time in ticks. The animation
                // system stores keyframe timestamps in ticks (from Assimp's
                // mTime); setCurrentTime expects the same unit.
                float timeInSeconds = animPreviewFrame / 30.0f;
                float timeInTicks   = timeInSeconds *
                    animPreviewAnimator->getCurrentAnimation()->getTicksPerSecond();
                animPreviewAnimator->setCurrentTime(timeInTicks);
                animPreviewAnimator->setSpeed(animPreviewPlaying ? animPreviewSpeed : 0.0f);

                // setCurrentTime only stores the time value — walk the skeleton
                // to produce the final bone matrices the shader reads.
                try
                {
                    const kNodeData &root = animPreviewAnimator->getCurrentAnimation()->getRootNode();
                    animPreviewAnimator->calculateBoneTransform(&root, kMat4(1.0f));
                }
                catch (const std::exception &)
                {
                    // Keep the last successfully computed pose.
                }
            }
        };
    }

    // Resolve the .animation file path
    fs::path animPath;
    auto it = manager->fileMap.find(asset.uuid);
    if (it != manager->fileMap.end())
        animPath = manager->projectPath / "Assets" / it->second.path;

    if (animPath.empty() || !fs::exists(animPath))
        { drawAssetThumbnail(gui, asset); return; }

    nlohmann::json j;
    try
    {
        std::ifstream f(animPath);
        if (!f.is_open()) { drawAssetThumbnail(gui, asset); return; }
        f >> j;
    }
    catch (...) { drawAssetThumbnail(gui, asset); return; }

    std::string animType = j.value("type", std::string("scene"));

    // Scene-type: simple info card
    if (animType != "mesh")
    {
        drawAssetThumbnail(gui, asset);
        gui->spacing();
        float dur = j.value("duration", 5.0f);
        float fps = j.value("fps", 30.0f);
        int numTracks = (int)j.value("tracks", nlohmann::json::array()).size();
        int numEvents = (int)j.value("events", nlohmann::json::array()).size();
        char infoBuf[256];
        snprintf(infoBuf, sizeof(infoBuf), "Duration: %.1fs\nFPS: %.0f\nTracks: %d\nEvents: %d",
                 dur, fps, numTracks, numEvents);
        ImGui::TextUnformatted(infoBuf);
        if (ImGui::Button("Open in Cinematic Editor", ImVec2(ImGui::GetContentRegionAvail().x, 0)))
        {
            if (manager->panelAnimation)
            {
                manager->panelAnimation->openFile(animPath.string());
                manager->pendingOpenAnimationEditor = true;
            }
        }
        return;
    }

    // --- Mesh animation ---
    std::string meshUuid = j.value("meshUuid", "");
    int startF = j.value("startFrame", 0);
    int endF   = j.value("endFrame", 30);
    if (meshUuid.empty()) { drawAssetThumbnail(gui, asset); return; }

    // Reload mesh/preview assets when selection changes
    if (animPreviewUuid != asset.uuid || animPreviewMeshUuid != meshUuid)
    {
        animPreviewUuid     = asset.uuid;
        animPreviewMeshUuid = meshUuid;
        animPreviewStartFrame = startF;
        animPreviewEndFrame   = endF;
        animPreviewStartFrameDraft = startF;
        animPreviewEndFrameDraft   = endF;

        // Load the root-motion options stored in the .animation file.
        animPreviewRootMotionRotation   = j.value("rootMotionRotation", false);
        animPreviewRootMotionPositionY  = j.value("rootMotionPositionY", false);
        animPreviewRootMotionPositionXZ = j.value("rootMotionPositionXZ", false);
        animPreviewRootMotionRotationDraft   = animPreviewRootMotionRotation;
        animPreviewRootMotionPositionYDraft  = animPreviewRootMotionPositionY;
        animPreviewRootMotionPositionXZDraft = animPreviewRootMotionPositionXZ;
        animPreview->clearMesh();
        delete animPreviewAnimator; animPreviewAnimator = nullptr;
        animPreviewClip = nullptr;
        delete animPreviewMat; animPreviewMat = nullptr;

        animPreview->resetView();
        animPreview->setLit(false);

        fs::path glbPath = manager->projectPath / "Library" / "ImportedAssets" / (meshUuid + ".glb");
        if (!fs::exists(glbPath)) { drawAssetThumbnail(gui, asset); return; }

        kAssetManager *am = manager->getAssetManager();
        if (!am) { drawAssetThumbnail(gui, asset); return; }

        kMesh *mesh = am->loadMesh(glbPath.generic_string());
        if (!mesh) { drawAssetThumbnail(gui, asset); return; }
        animPreview->setMesh(mesh);

        // Phong material (supports bone skinning) — apply to submeshes that
        // don't already have a valid shader from the GLB file.  Use
        // setChildren=false and manually recurse (same pattern as
        // applyDefaultMaterial in the model viewer).
        kShader *shader = am->loadGlslFromResource("SHADER_MESH_PHONG");
        if (shader)
        {
            animPreviewMat = new kMaterial();
            animPreviewMat->setShader(shader);
            animPreviewMat->setDiffuseColor(kVec3(0.8f, 0.8f, 0.8f));
            animPreviewMat->setAmbientColor(kVec3(0.3f, 0.3f, 0.3f));
            animPreviewMat->setSpecularColor(kVec3(0.2f, 0.2f, 0.2f));
            animPreviewMat->setShininess(16.0f);

            std::function<void(kMesh *)> applyMat = [&](kMesh *m)
            {
                kMaterial *existing = m->getMaterial();
                if (!existing || !existing->getShader() ||
                    existing->getShader()->getShaderProgram() == 0)
                    m->setMaterial(animPreviewMat, false); // false = don't auto-apply to children
                for (kObject *c : m->getChildren())
                    if (c->getType() == NODE_TYPE_MESH)
                        applyMat(static_cast<kMesh *>(c));
            };
            applyMat(mesh);
        }

        // Skeletal animation — search the entire hierarchy for bones
        // (the root may be just a transform container).  Load the clip
        // bound to the root mesh (so bone-name→id maps resolve correctly),
        // then share one kAnimator across every bone-bearing submesh.
        bool hasBones = false;
        {
            std::function<void(kMesh *)> checkBones = [&](kMesh *m)
            {
                if (hasBones) return;
                if (m->getBoneCount() > 0) { hasBones = true; return; }
                for (kObject *c : m->getChildren())
                    if (c->getType() == NODE_TYPE_MESH)
                        checkBones(static_cast<kMesh *>(c));
            };
            checkBones(mesh);
        }
        if (hasBones)
        {
            // loadAnimation throws if the GLB has bone data but no animation
            // clips — that's legitimate (static skinned mesh), so guard it.
            try
            {
                kSkeletalAnimation *skel = am->loadAnimation(glbPath.generic_string(), mesh);
                if (skel)
                {
                    animPreviewClip = skel;
                    // Note: the root-motion flags are intentionally NOT applied
                    // to the preview clip — the preview always plays the full
                    // animation (root motion visible). The flags only take
                    // effect at game time, where the root motion is redirected
                    // to scripts as delta position/rotation.
                    animPreviewAnimator = new kAnimator(skel);

                    std::function<void(kMesh *)> applyAnim = [&](kMesh *m)
                    {
                        if (m->getBoneCount() > 0)
                            m->setAnimator(animPreviewAnimator);
                        for (kObject *c : m->getChildren())
                            if (c->getType() == NODE_TYPE_MESH)
                                applyAnim(static_cast<kMesh *>(c));
                    };
                    applyAnim(mesh);

                    // Show the start-frame pose immediately instead of the
                    // bind pose while waiting for the user to press Play.
                    float startTicks = (animPreviewStartFrame / 30.0f) *
                        skel->getTicksPerSecond();
                    animPreviewAnimator->setCurrentTime(startTicks);
                    const kNodeData &initRoot = skel->getRootNode();
                    try
                    {
                        animPreviewAnimator->calculateBoneTransform(&initRoot, kMat4(1.0f));
                    }
                    catch (const std::exception &)
                    {
                        // Malformed keyframe channel — leave the bind pose.
                    }
                }
            }
            catch (const std::exception &)
            {
                // static skinned mesh — no animation clips, that's fine
            }
        }

        animPreview->frameToContent();

        animPreviewFrame   = (float)startF;
        animPreviewPlaying = false;
    }

    // Expand the preview and the .animation interface controls to the full
    // inspector width so they follow the window size instead of being pinned
    // to a fixed 256px column.
    float avail = ImGui::GetContentRegionAvail().x;
    float sz = std::max(avail, 1.0f);

    // Match the offscreen target to the drawn size so the preview stays sharp
    // rather than being stretched to fit the wider layout.
    animPreview->resize((int)sz);

    // Advance the clip and compute the skinned pose (via onUpdate), then render
    // the shared preview widget.
    animPreview->render();
    animPreview->draw("##animPreviewer", false, sz);

    // Left-align the .animation interface controls with the preview image.
    float ox = 0.0f;

    gui->spacing();

    // Progress bar
    float progress = 0.0f;
    int numFrames = (animPreviewEndFrame - animPreviewStartFrame);
    if (numFrames > 0)
        progress = (animPreviewFrame - (float)animPreviewStartFrame) / (float)numFrames;
    progress = std::clamp(progress, 0.0f, 1.0f);

    char frameLabel[64];
    snprintf(frameLabel, sizeof(frameLabel), "Frame %d / %d  (%.1f%%)",
             (int)animPreviewFrame, animPreviewEndFrame, progress * 100.0f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    ImGui::ProgressBar(progress, ImVec2(sz, 0), frameLabel);

    // Playback buttons
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    if (ImGui::Button(animPreviewPlaying ? "|| Pause" : "> Play", ImVec2(sz * 0.32f, 0)))
        animPreviewPlaying = !animPreviewPlaying;
    ImGui::SameLine();
    if (ImGui::Button("Stop", ImVec2(sz * 0.32f, 0)))
    {
        animPreviewPlaying = false;
        animPreviewFrame   = (float)animPreviewStartFrame;
    }
    ImGui::SameLine();
    propFieldBool("Loop", &animPreviewLoop);

    // Info row
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    char infoBuf[128];
    snprintf(infoBuf, sizeof(infoBuf), "Mesh: %s  |  Frames: %d - %d",
             meshUuid.substr(0, 12).c_str(), animPreviewStartFrame, animPreviewEndFrame);
    ImGui::TextUnformatted(infoBuf);

    // Start/End frame editing — these values live here in the inspector now
    // that mesh-extracted .animation files no longer open in the editor.
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    ImGui::SetNextItemWidth((sz - ImGui::GetStyle().ItemSpacing.x) * 0.5f);
    propFieldInt("Start Frame", &animPreviewStartFrameDraft, 1, 0, 1000);
    ImGui::SameLine();
    ImGui::SetNextItemWidth((sz - ImGui::GetStyle().ItemSpacing.x) * 0.5f);
    propFieldInt("End Frame", &animPreviewEndFrameDraft, 1, 0, 1000);

    // -----------------------------------------------------------------------
    // Root Motion options — which root-bone channels are redirected to scripts
    // at game time (exposed as the animator's delta position/rotation) instead
    // of being applied to the object. The preview always shows the full
    // animation including root motion.
    // -----------------------------------------------------------------------
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    ImGui::Separator();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    ImGui::TextUnformatted("Root Motion");
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);

    // The checkboxes take effect immediately — each toggle commits the value
    // and writes it to the .animation file (no Apply needed). The preview
    // always shows the full animation; the options only matter at game time,
    // where the root motion is redirected to scripts as delta position/rotation.
    auto saveRootMotionFlags = [&]()
    {
        animPreviewRootMotionRotation   = animPreviewRootMotionRotationDraft;
        animPreviewRootMotionPositionY  = animPreviewRootMotionPositionYDraft;
        animPreviewRootMotionPositionXZ = animPreviewRootMotionPositionXZDraft;
        try
        {
            nlohmann::json outJ;
            {
                std::ifstream in(animPath);
                if (in.is_open())
                    in >> outJ;
            }
            outJ["rootMotionRotation"]   = animPreviewRootMotionRotation;
            outJ["rootMotionPositionY"]  = animPreviewRootMotionPositionY;
            outJ["rootMotionPositionXZ"] = animPreviewRootMotionPositionXZ;
            std::ofstream out(animPath);
            if (out.is_open())
                out << outJ.dump(4);
        }
        catch (...) {}
    };

    if (propFieldBool("Root transform rotation", &animPreviewRootMotionRotationDraft))
        saveRootMotionFlags();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    if (propFieldBool("Root transform position (Y)", &animPreviewRootMotionPositionYDraft))
        saveRootMotionFlags();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    if (propFieldBool("Root transform position (XZ)", &animPreviewRootMotionPositionXZDraft))
        saveRootMotionFlags();

    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ox);
    if (ImGui::Button("Apply", ImVec2((sz - ImGui::GetStyle().ItemSpacing.x) * 0.5f, 0)))
    {
        if (animPreviewEndFrameDraft < animPreviewStartFrameDraft)
            animPreviewEndFrameDraft = animPreviewStartFrameDraft;

        animPreviewStartFrame = animPreviewStartFrameDraft;
        animPreviewEndFrame   = animPreviewEndFrameDraft;

        // Commit the root-motion options (they take effect at game time; the
        // preview keeps showing the full animation including root motion).
        animPreviewRootMotionRotation   = animPreviewRootMotionRotationDraft;
        animPreviewRootMotionPositionY  = animPreviewRootMotionPositionYDraft;
        animPreviewRootMotionPositionXZ = animPreviewRootMotionPositionXZDraft;

        if (animPreviewFrame < (float)animPreviewStartFrame)
            animPreviewFrame = (float)animPreviewStartFrame;
        if (animPreviewFrame > (float)animPreviewEndFrame)
            animPreviewFrame = (float)animPreviewEndFrame;
        animPreviewPlaying = false;

        try
        {
            nlohmann::json outJ;
            {
                std::ifstream in(animPath);
                if (in.is_open())
                    in >> outJ;
            }
            outJ["startFrame"] = animPreviewStartFrame;
            outJ["endFrame"]   = animPreviewEndFrame;
            outJ["rootMotionRotation"]   = animPreviewRootMotionRotation;
            outJ["rootMotionPositionY"]  = animPreviewRootMotionPositionY;
            outJ["rootMotionPositionXZ"] = animPreviewRootMotionPositionXZ;
            std::ofstream out(animPath);
            if (out.is_open())
                out << outJ.dump(4);
        }
        catch (...) {}
    }
    ImGui::SameLine();
    if (ImGui::Button("Revert", ImVec2((sz - ImGui::GetStyle().ItemSpacing.x) * 0.5f, 0)))
    {
        animPreviewStartFrameDraft = animPreviewStartFrame;
        animPreviewEndFrameDraft   = animPreviewEndFrame;
        animPreviewRootMotionRotationDraft   = animPreviewRootMotionRotation;
        animPreviewRootMotionPositionYDraft  = animPreviewRootMotionPositionY;
        animPreviewRootMotionPositionXZDraft = animPreviewRootMotionPositionXZ;
    }
}

// ---------------------------------------------------------------------------
// Per-section prefab dirty detection
// ---------------------------------------------------------------------------

/** @brief Tracks which inspector sections of a prefab instance differ from the source template. */
struct PrefabDirtySections
{
    bool mesh    = false;
    bool light   = false;
    bool camera  = false;
    bool audio   = false;
    bool particle = false;
    bool scripts = false;
};

/** @brief Maps a top-level JSON key to the inspector section it belongs to. */
static const char *keyToSection(const std::string &key)
{
    // Mesh section keys
    if (key == "file_name" || key == "reference" || key == "material_uuid" ||
        key == "cast_shadow" || key == "receive_shadow")
        return "mesh";

    // Light section keys
    if (key == "power" || key == "diffuse" || key == "specular" ||
        key == "constant" || key == "linear" || key == "quadratic" ||
        key == "cutoff" || key == "outer_cutoff" || key == "distance" ||
        key == "light_type")
        return "light";

    // Camera section keys
    if (key == "fov" || key == "near_clip" || key == "far_clip" ||
        key == "aspect_ratio" || key == "scene_uuid" || key == "look_at" ||
        key == "up_axis" || key == "type")
        return "camera";

    // Audio section keys
    if (key == "audio_sources")
        return "audio";

    // Particle section keys
    if (key == "particles" || key == "particle")
        return "particle";

    // Scripts / physics / character / nav / listener keys
    if (key == "scripts" || key == "script" ||
        key == "physics_desc" || key == "physics" ||
        key == "character_desc" || key == "character" ||
        key == "nav_mesh_desc" || key == "navmesh_surface" ||
        key == "audio_listeners")
        return "scripts";

    return nullptr; // unknown or child key — not mapped to a top-level section
}

/**
 * @brief Compares the live instance JSON against the prefab template to determine
 *        which inspector sections have been modified (excluding transform).
 *
 * Skips identity keys (uuid, prefab_ref, template_uuid) and transform keys
 * (position, rotation, scale). Children are recursed into but their dirty status
 * is NOT propagated to parent sections — only top-level key changes matter.
 */
static PrefabDirtySections computePrefabDirtySections(
    const nlohmann::json &templateRoot,
    const nlohmann::json &instanceJson)
{
    PrefabDirtySections dirty;

    // Keys that are identity/transform/linkage or camera-derived and therefore
    // expected to differ between a prefab template and a live instance.
    auto isTransient = [](const std::string &k) -> bool {
        return k == "uuid" || k == "position" || k == "rotation" || k == "scale" ||
               k == "prefab_ref" || k == "template_uuid" ||
               k == "look_at" || k == "up_axis" ||
               k == "aspect_ratio" || k == "scene_uuid";
    };

    // Collect all top-level keys from both objects, skipping transients.
    std::set<std::string> keys;
    auto collectKeys = [&](const nlohmann::json &j, std::set<std::string> &out)
    {
        for (auto it = j.begin(); it != j.end(); ++it)
        {
            const std::string &k = it.key();
            if (isTransient(k))
                continue;
            out.insert(k);
        }
    };
    collectKeys(templateRoot, keys);
    collectKeys(instanceJson, keys);

    for (const std::string &k : keys)
    {
        bool aHas = templateRoot.contains(k);
        bool bHas = instanceJson.contains(k);

        // Key missing in one side → dirty, unless the other side is an empty
        // array (older templates may omit keys that newer serialization emits as []).
        if (aHas != bHas)
        {
            if (!aHas && bHas && instanceJson[k].is_array() && instanceJson[k].empty())
                continue; // template missing key, instance has [] → equivalent
            if (!bHas && aHas && templateRoot[k].is_array() && templateRoot[k].empty())
                continue; // instance missing key, template has [] → equivalent

            const char *sec = keyToSection(k);
            if (sec)
            {
                if      (strcmp(sec, "mesh")     == 0) dirty.mesh     = true;
                else if (strcmp(sec, "light")    == 0) dirty.light    = true;
                else if (strcmp(sec, "camera")   == 0) dirty.camera   = true;
                else if (strcmp(sec, "audio")    == 0) dirty.audio    = true;
                else if (strcmp(sec, "particle") == 0) dirty.particle = true;
                else if (strcmp(sec, "scripts")  == 0) dirty.scripts  = true;
            }
            continue;
        }

        // Both have the key — compare values.
        if (templateRoot[k] != instanceJson[k])
        {
            const char *sec = keyToSection(k);
            if (sec)
            {
                if      (strcmp(sec, "mesh")     == 0) dirty.mesh     = true;
                else if (strcmp(sec, "light")    == 0) dirty.light    = true;
                else if (strcmp(sec, "camera")   == 0) dirty.camera   = true;
                else if (strcmp(sec, "audio")    == 0) dirty.audio    = true;
                else if (strcmp(sec, "particle") == 0) dirty.particle = true;
                else if (strcmp(sec, "scripts")  == 0) dirty.scripts  = true;
            }
        }
    }

    return dirty;
}

/** @brief Finds the template node a live prefab-instance node was derived from. */
static const nlohmann::json *findTemplateNodeByUuid(const nlohmann::json &node, const kString &templateUuid)
{
    if (!node.is_object() || templateUuid.empty())
        return nullptr;
    if (node.value("uuid", kString("")) == templateUuid)
        return &node;
    if (node.contains("children") && node["children"].is_array())
    {
        for (const auto &child : node["children"])
            if (const nlohmann::json *found = findTemplateNodeByUuid(child, templateUuid))
                return found;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Main draw
// ---------------------------------------------------------------------------
void PanelInspector::draw(bool &opened)
{
    if (!opened)
        return;

    // Finalize any section left active by the previous frame (the inspector can
    // switch between object / asset views between frames).
    endPropSection();

    // Shader editor active and last focused: take over the inspector with the
    // live shader preview. Focusing another panel hands the inspector back.
    if (manager->shaderPreview.active && manager->lastFocusedPanel == Manager::FocusedPanel::Shader)
    {
        gui->windowStart("Inspector", &opened);
        drawShaderPreview();
        gui->windowEnd();
        return;
    }

    if (!manager->projectOpened)
        gui->beginDisabled(true);

    // The .animation inspector keeps the default Inspector window padding like
    // every other asset type; its content is merely left-aligned (see
    // drawAnimationPreview) rather than horizontally centered.
    gui->windowStart("Inspector", &opened);
    focused = gui->isWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    // Ingame UI editing takes priority while the UI editor is the last focused
    // panel, or it currently owns focus, and a widget is selected. While the
    // Inspector itself owns focus (the user is editing a widget value) the widget
    // form stays pinned: clicking inside the Inspector must not flip the content
    // over to a scene object because another panel's selection changed in the
    // background.
    const bool keepGuiWidgetContext = focused && lastShowedGuiWidget;
    if (manager->panelGui != nullptr && manager->panelGui->visible &&
        (manager->lastFocusedPanel == Manager::FocusedPanel::Gui ||
         manager->panelGui->focused || keepGuiWidgetContext) &&
        manager->panelGui->hasSelectedWidget())
    {
        lastShowedGuiWidget = true;
        manager->panelGui->drawSelectedInspector();
        gui->windowEnd();
        if (!manager->projectOpened)
            gui->endDisabled();
        return;
    }
    lastShowedGuiWidget = false;

    // Animator editing takes priority while the animator editor is the last
    // focused panel, it currently owns focus, or its animation picker popup is
    // open. The Inspector's own focus is deliberately excluded so that clicking
    // the Inspector (e.g. after selecting a Project asset) does not yank the
    // Inspector back to the animator form.
    if (manager->panelAnimator != nullptr && manager->panelAnimator->visible &&
        (manager->lastFocusedPanel == Manager::FocusedPanel::Animator ||
         manager->panelAnimator->focused || manager->panelAnimator->isAnimPickerOpen()) &&
        (manager->panelAnimator->hasSelectedState() ||
         manager->panelAnimator->hasSelectedTransition()))
    {
        manager->panelAnimator->drawSelectedInspector();
        gui->windowEnd();
        if (!manager->projectOpened)
            gui->endDisabled();
        return;
    }

    // Cinematic editing takes priority while the Cinematic editor is the last
    // focused panel (or currently owns focus) and a track/keyframe is selected.
    // The Inspector then shows the variable/property of that key so its value
    // can be typed and keyed — UI widget tracks have no gizmo, so this is the
    // only place their animated value can be changed.
    if (manager->panelAnimation != nullptr &&
        (manager->lastFocusedPanel == Manager::FocusedPanel::Animation ||
         manager->panelAnimation->focused) &&
        manager->panelAnimation->hasSelectedKey())
    {
        manager->panelAnimation->drawSelectedInspector();
        gui->windowEnd();
        if (!manager->projectOpened)
            gui->endDisabled();
        return;
    }

    // The Project panel drives the inspector when it was the last focused
    // panel. As a fallback, also show the project selection when no scene
    // object or scene is selected and no other panel owns an explicit context.
    bool projectFocused = (manager->lastFocusedPanel == Manager::FocusedPanel::Project);
    bool fallbackProject = !projectFocused &&
                           manager->getActiveSelectedObjects().empty() &&
                           manager->selectedScene == nullptr;
    if (manager->panelProject != nullptr && (projectFocused || fallbackProject))
    {
        auto asset = manager->panelProject->getProjectSelection();
        if (asset.count > 1)
        {
            gui->spacing();
            kString text = std::to_string(asset.count) + " items selected";
            float tw = gui->calcTextSize(text).x;
            gui->setCursorPosX(gui->getCursorPosX() + (gui->getContentRegionAvail().x - tw) * 0.5f);
            gui->textDisabled(text);
            gui->windowEnd();
            if (!manager->projectOpened)
                gui->endDisabled();
            return;
        }
        if (asset.count == 1)
        {
            if (asset.isFolder)
            {
                drawInlineIcon(iconFileFolder, "Folder");
                gui->sameLine(0, 4.0f);
                gui->textUnformatted(asset.name.c_str());
            }
            else
            {
                drawInlineIcon(getFileTypeIcon(asset.fileType), asset.fileType.c_str());
                gui->sameLine(0, 4.0f);
                gui->textUnformatted(asset.name.c_str());
            }
            gui->spacing();
            gui->separator();
            gui->spacing();
            if (!asset.isFolder && (asset.fileType == "mesh" || asset.fileType == "meshInstance"))
                drawModelViewer(asset);
            else if (!asset.isFolder && asset.fileType == "material")
                drawMaterialViewer(asset);
            else if (!asset.isFolder &&
                     (asset.fileType == "animation" || asset.fileType == "cinematic"))
                drawAnimationPreview(asset);
            else if (!asset.isFolder && asset.fileType == "prefab")
                drawPrefabPreview(asset);
            else if (!asset.isFolder && asset.fileType == "audio")
                drawAudioAssetPreview(gui, asset, manager);
            else
                drawAssetThumbnail(gui, asset);
            if (!asset.isFolder)
            {
                if (asset.fileType == "mesh" || asset.fileType == "meshInstance")
                    drawMeshImportSettings(gui, asset, manager);
                else if (asset.fileType == "image")
                    drawImageImportSettings(gui, asset, manager);
                else if (asset.fileType == "audio")
                    drawAudioImportSettings(gui, asset, manager);
                else if (asset.fileType == "material")
                    drawMaterialInspector(asset);
            }
            gui->windowEnd();
            if (!manager->projectOpened)
                gui->endDisabled();
            return;
        }
        if (projectFocused)
        {
            // The project is the active context but no asset is selected.
            gui->spacing();
            const char *text = "No asset selected";
            float tw = gui->calcTextSize(text).x;
            gui->setCursorPosX(gui->getCursorPosX() + (gui->getContentRegionAvail().x - tw) * 0.5f);
            gui->textDisabled(text);
            gui->windowEnd();
            if (!manager->projectOpened)
                gui->endDisabled();
            return;
        }
    }

    if (manager->worldSelected && !manager->hierarchyShowsPrefab)
    {
        drawInlineIcon(iconObjScene, "World");
        gui->sameLine(0, 4.0f);
        gui->textUnformatted("World");
        gui->spacing();
        gui->separator();
        gui->spacing();

        if (sectionHeader(gui, "World", false))
        {
            if (beginPropTable(gui, "WorldTable"))
            {
                kWorld *world = manager->getWorld();
                propLabel(gui, "Active Camera");

                const auto &cams = world ? world->getCameras() : std::vector<kCamera *>{};
                std::vector<kCamera *> gameCams;
                for (kCamera *c : cams)
                    if (c != manager->editorCamera)
                        gameCams.push_back(c);

                int curIdx = -1;
                for (int i = 0; i < (int)gameCams.size(); ++i)
                    if (gameCams[i] == manager->defaultGameCamera)
                    {
                        curIdx = i;
                        break;
                    }

                std::vector<std::string> camNames;
                camNames.push_back("(None)");
                for (kCamera *c : gameCams)
                    camNames.push_back(c->getName().empty() ? "(unnamed)" : c->getName());

                int comboIdx = (curIdx >= 0) ? curIdx + 1 : 0;
                std::vector<const char *> camNamePtrs;
                for (auto &s : camNames)
                    camNamePtrs.push_back(s.c_str());

                gui->setNextItemWidth(-FLT_MIN);
                if (ImGui::Combo("##ActiveCamera", &comboIdx, camNamePtrs.data(), (int)camNamePtrs.size()))
                    manager->defaultGameCamera = (comboIdx == 0) ? nullptr : gameCams[comboIdx - 1];

                propTableEnd(gui);
            }
        }
    }
    else if (manager->selectedScene != nullptr)
    {
        kScene *scene = manager->selectedScene;
        drawInlineIcon(iconObjScene, "Scene");
        gui->sameLine(0, 4.0f);
        {
            char nameBuf[256];
            strncpy_s(nameBuf, sizeof(nameBuf), scene->getName().c_str(), _TRUNCATE);
            gui->setNextItemWidth(-FLT_MIN);
            if (ImGui::InputText("##SceneName", nameBuf, sizeof(nameBuf),
                                 ImGuiInputTextFlags_EnterReturnsTrue))
            {
                kString before = scene->getName();
                kString after = kString(nameBuf);
                if (before != after)
                {
                    scene->setName(after);
                    kScene *cap = scene;
                    manager->undoRedo.push(std::make_unique<PropertyCommand>(
                        [cap, before]()
                        { cap->setName(before); },
                        [cap, after]()
                        { cap->setName(after); }));
                }
            }
        }
        gui->spacing();
        gui->separator();
        gui->spacing();
        drawSceneSection(gui, scene, manager);
    }
    else
    {

        size_t selCount = manager->getActiveSelectedObjects().size();

        if (selCount == 0)
        {
            gui->spacing();
            const char *text = "Nothing is selected";
            float tw = gui->calcTextSize(text).x;
            gui->setCursorPosX(gui->getCursorPosX() + (gui->getContentRegionAvail().x - tw) * 0.5f);
            gui->textDisabled(text);
        }
        else if (selCount > 1)
        {
            gui->spacing();
            kString text = std::to_string(selCount) + " objects selected";
            float tw = gui->calcTextSize(text).x;
            gui->setCursorPosX(gui->getCursorPosX() + (gui->getContentRegionAvail().x - tw) * 0.5f);
            gui->textDisabled(text);

        }
        else
        {
            kObject *obj = manager->getActiveSelectedObject();

            if (obj == nullptr)
            {
                gui->textDisabled("(object not found)");
            }
            else
            {
                kNodeType type = obj->getType();

                // Prefab instance roots use the prefab icon regardless of
                // underlying object type, consistent with the hierarchy panel.
                bool isPrefabRoot = !obj->getPrefabRef().empty();
                bool isPrefabDirty = isPrefabRoot && manager->isPrefabDirty(obj);

                // Ingame UI layout hosts and particle systems are plain kObjects
                // whose role lives in the editor-side registries / components,
                // so detect them explicitly for the type badge and icon.
                const bool isUiObject = !manager->getObjectUiAsset(obj->getUuid()).empty();
                const bool isParticleObject = !obj->getParticles().empty();

                ImTextureRef typeIcon = isPrefabRoot ? (isPrefabDirty ? iconObjPrefabEdited : iconObjPrefab) : iconObjMesh;
                const char *typeLabel = isPrefabRoot ? "Prefab" : "Mesh";

                if (!isPrefabRoot)
                {
                    if (isUiObject)
                    {
                        typeIcon = iconObjUi;
                        typeLabel = "Ingame UI";
                    }
                    else if (isParticleObject)
                    {
                        typeIcon = iconObjParticle;
                        typeLabel = "Particle";
                    }
                    // For kMesh objects flagged as terrain (via setSerializeType),
                    // show the terrain icon/label so the hierarchy and inspector
                    // remain consistent for terrain tiles.
                    else if (type == NODE_TYPE_MESH)
                    {
                        kMesh *asMesh = dynamic_cast<kMesh *>(obj);
                        if (asMesh && asMesh->getSerializeType() == "terrain")
                        {
                            typeIcon = iconObjTerrain;
                            typeLabel = "Terrain";
                        }
                    }
                    else if (type == NODE_TYPE_LIGHT)
                    {
                        typeIcon = iconObjLight;
                        typeLabel = "Light";
                    }
                    else if (type == NODE_TYPE_AUDIO)
                    {
                        // Differentiate Audio Source vs Audio Listener based on
                        // which component descriptors are attached to the object.
                        if (!obj->getAudioListeners().empty() && obj->getAudioSources().empty())
                        {
                            typeIcon  = iconObjAudioListener;
                            typeLabel = "Audio Listener";
                        }
                        else if (!obj->getAudioSources().empty() && obj->getAudioListeners().empty())
                        {
                            typeIcon  = iconObjAudio;
                            typeLabel = "Audio Source";
                        }
                        else
                        {
                            typeIcon  = iconObjAudio;
                            typeLabel = "Audio";
                        }
                    }
                    else if (type == NODE_TYPE_CAMERA)
                    {
                        typeIcon = iconObjCamera;
                        typeLabel = "Camera";
                    }
                    else if (type == NODE_TYPE_TERRAIN)
                    {
                        typeIcon = iconObjTerrain;
                        typeLabel = "Terrain";
                    }
                    else if (type == NODE_TYPE_DECAL)
                    {
                        typeIcon = iconObjMesh;
                        typeLabel = "Decal";
                    }
                    else if (type == NODE_TYPE_LIGHT_PROBE_GROUP ||
                             type == NODE_TYPE_REFLECTION_PROBE_GROUP)
                    {
                        typeIcon = iconObjMesh;
                        typeLabel = (type == NODE_TYPE_LIGHT_PROBE_GROUP)
                                        ? "Light Probe Group"
                                        : "Reflection Probe Group";
                    }
                    else if (type == NODE_TYPE_LIGHT_PROBE)
                    {
                        typeIcon = iconObjLight;
                        typeLabel = "Light Probe";
                    }
                    else if (type == NODE_TYPE_REFLECTION_PROBE)
                    {
                        typeIcon = iconObjLight;
                        typeLabel = "Reflection Probe";
                    }
                }

                // Terrain tiles are authored directly in the Inspector: while a
                // terrain tile is selected, the Inspector shows the whole terrain
                // editor (tile settings, brushes, effect layers, materials and
                // collider) and nothing else.
                //
                // Any object whose mesh serializes as "terrain" counts, whatever
                // its node type — the Hierarchy's icon logic does the same, so a
                // tile selected from the tree gets the identical editor as one
                // picked in the World viewport.
                bool isTerrainObj = (type == NODE_TYPE_TERRAIN);
                if (!isTerrainObj)
                {
                    if (kMesh *tm = dynamic_cast<kMesh *>(obj))
                        isTerrainObj = (tm->getSerializeType() == "terrain");
                }

                // Final fallback: resolve the active selection through the terrain
                // manager. This keeps the terrain editor visible even when the
                // object's type flags cannot be trusted (e.g. a tile mesh rebuilt
                // by sculpting/painting since the Hierarchy last refreshed).
                if (!isTerrainObj && manager->panelTerrain &&
                    manager->panelTerrain->getSelectedTerrainTile(manager->terrainManager))
                    isTerrainObj = true;

                if (isTerrainObj)
                {
                    if (manager->panelTerrain)
                        manager->panelTerrain->drawContents();
                    else
                        gui->textDisabled("Terrain editor unavailable.");
                }
                else
                {
                drawInlineIcon(typeIcon, typeLabel);
                gui->sameLine(0, 4.0f);

                {
                    char nameBuf[256];
                    strncpy_s(nameBuf, sizeof(nameBuf), obj->getName().c_str(), _TRUNCATE);
                    gui->setNextItemWidth(-FLT_MIN);
                    if (ImGui::InputText("##ObjName", nameBuf, sizeof(nameBuf),
                                         ImGuiInputTextFlags_EnterReturnsTrue))
                    {
                        kString before = obj->getName();
                        kString after = kString(nameBuf);
                        if (before != after)
                        {
                            obj->setName(after);
                            kObject *cap = obj;
                            manager->undoRedo.push(std::make_unique<PropertyCommand>(
                                [cap, before]()
                                { cap->setName(before); },
                                [cap, after]()
                                { cap->setName(after); }));
                        }
                    }
                }

                {
                    bool active = obj->getActive();
                    bool prevActive = active;
                    if (propFieldBool("Active", &active))
                    {
                        obj->setActive(active);
                        manager->projectSaved = false;
                        manager->refreshWindowTitle();
                        kObject *cap = obj;
                        bool after = active;
                        bool before = prevActive;
                        manager->undoRedo.push(std::make_unique<PropertyCommand>(
                            [cap, before]()
                            { cap->setActive(before); },
                            [cap, after]()
                            { cap->setActive(after); }));
                    }

                    gui->sameLine();
                    {
                        bool isStatic = obj->getStatic();
                        bool prevIsStatic = isStatic;
                        if (propFieldBool("Static", &isStatic))
                        {
                            obj->setStatic(isStatic);
                            manager->dirtySceneOctrees();
                            manager->projectSaved = false;
                            manager->refreshWindowTitle();
                            kObject *cap = obj;
                            bool after = isStatic;
                            bool before = prevIsStatic;
                            manager->undoRedo.push(std::make_unique<PropertyCommand>(
                                [cap, before]()
                                { cap->setStatic(before); },
                                [cap, after]()
                                { cap->setStatic(after); }));
                        }
                    }
                }

                // --- Tag + Layer dropdowns (multi-select, Unity-style) --------
                {
                    // Multiple tags, toggled with checkboxes.
                    std::vector<kString> tags = obj->getTags();
                    kString tagPreview = "(Untagged)";
                    if (!tags.empty())
                    {
                        tagPreview.clear();
                        for (size_t i = 0; i < tags.size(); ++i)
                        {
                            if (i) tagPreview += ", ";
                            tagPreview += tags[i];
                        }
                    }
                    gui->alignTextToFramePadding();
                    gui->text("Tag");
                    gui->sameLine(0, 8.0f);
                    gui->setNextItemWidth(150.0f);
                    if (ImGui::BeginCombo("##ObjTags", tagPreview.c_str()))
                    {
                        for (const auto &t : manager->tagSettings.tags)
                        {
                            bool on = obj->hasTag(t);
                            if (propFieldBool(t.c_str(), &on))
                            {
                                if (on) obj->addTag(t);
                                else    obj->removeTag(t);
                                manager->projectSaved = false;
                                manager->refreshWindowTitle();
                            }
                        }
                        ImGui::Separator();
                        if (ImGui::Selectable("Edit Tags..."))
                            manager->showTagEditor = true;
                        ImGui::EndCombo();
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Assign one or more project-defined tags.");

                    // Multiple layers (bitmask), toggled with checkboxes.
                    gui->sameLine(0, 12.0f);
                    gui->alignTextToFramePadding();
                    gui->text("Layer");
                    gui->sameLine(0, 8.0f);
                    gui->setNextItemWidth(150.0f);
                    uint32_t layerMask = obj->getLayerMask();
                    kString layerPreview = layerMaskPreview(manager->layerSettings.layers, layerMask);
                    if (ImGui::BeginCombo("##ObjLayers", layerPreview.c_str()))
                    {
                        for (size_t i = 0; i < manager->layerSettings.layers.size() && i < 32; ++i)
                        {
                            bool on = (layerMask & (1u << i)) != 0u;
                            if (propFieldBool(manager->layerSettings.layers[i].c_str(), &on))
                            {
                                if (on) layerMask |= (1u << i);
                                else    layerMask &= ~(1u << i);
                                obj->setLayerMask(layerMask);
                                // Keep the legacy single physics layer in sync
                                // with the lowest selected layer.
                                if (obj->getHasPhysicsDesc())
                                {
                                    int li = lowestSetLayer(layerMask);
                                    obj->getPhysicsDesc().layer =
                                        (li >= 0 && li < (int)manager->layerSettings.layers.size())
                                            ? manager->layerSettings.layers[li]
                                            : "Default";
                                }
                                manager->projectSaved = false;
                                manager->refreshWindowTitle();
                            }
                        }
                        ImGui::Separator();
                        if (ImGui::Selectable("Edit Layers..."))
                            manager->showLayerEditor = true;
                        ImGui::EndCombo();
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Objects can belong to multiple layers; used to filter physics, decals and navigation.");
                    gui->spacing();
                }

                drawTransformSection(gui, obj, manager);

                // Objects linked to a .ui asset expose 2D/3D GUI placement and
                // pointer-forwarding options.
                if (!manager->getObjectUiAsset(obj->getUuid()).empty())
                    drawUiObjectSection(gui, obj, manager);

                // Determine which sections of this prefab node differ from the
                // source template, so only actually-modified property labels
                // turn yellow/orange (not every label on a dirty prefab). Works
                // for the instance root and for any child selected in the scene.
                kObject *prefabInstanceRoot = manager->findPrefabInstanceRoot(obj);
                PrefabDirtySections dirtySections;
                if (prefabInstanceRoot != nullptr)
                {
                    kString prefabUuid = prefabInstanceRoot->getPrefabRef();
                    nlohmann::json templateRoot;
                    auto it = manager->prefabTemplateCache.find(prefabUuid);
                    if (it != manager->prefabTemplateCache.end())
                    {
                        templateRoot = it->second;
                    }
                    else
                    {
                        // Fallback: load the template on the fly (populates cache too).
                        manager->isPrefabDirty(prefabInstanceRoot);
                        auto it2 = manager->prefabTemplateCache.find(prefabUuid);
                        if (it2 != manager->prefabTemplateCache.end())
                            templateRoot = it2->second;
                    }
                    if (!templateRoot.is_null())
                    {
                        if (prefabInstanceRoot == obj)
                        {
                            dirtySections = computePrefabDirtySections(templateRoot, obj->serialize());
                        }
                        else
                        {
                            const nlohmann::json *tplNode =
                                findTemplateNodeByUuid(templateRoot, obj->getTemplateUuid());
                            if (tplNode != nullptr)
                                dirtySections = computePrefabDirtySections(*tplNode, obj->serialize());
                        }
                    }
                }

                if (type == NODE_TYPE_MESH)
                    drawMeshSection(gui, static_cast<kMesh *>(obj), manager, manager->panelTerrain, dirtySections.mesh);
                else if (type == NODE_TYPE_LIGHT)
                    drawLightSection(gui, static_cast<kLight *>(obj), manager, dirtySections.light);
                else if (type == NODE_TYPE_CAMERA)
                    drawCameraSection(gui, static_cast<kCamera *>(obj), manager, dirtySections.camera);
                else if (type == NODE_TYPE_AUDIO && !obj->getAudioSources().empty())
                    drawAudioSection(gui, obj, manager, dirtySections.audio, iconFileAudio);
                else if (type == NODE_TYPE_DECAL)
                    drawDecalSection(gui, static_cast<kDecal *>(obj), manager);
                else if (type == NODE_TYPE_LIGHT_PROBE_GROUP)
                    drawLightProbeGroupSection(gui, static_cast<kLightProbeGroup *>(obj), manager);
                else if (type == NODE_TYPE_REFLECTION_PROBE_GROUP)
                    drawReflectionProbeGroupSection(gui, static_cast<kReflectionProbeGroup *>(obj), manager);
                else if (type == NODE_TYPE_LIGHT_PROBE)
                    drawLightProbeSection(gui, static_cast<kLightProbe *>(obj), manager);
                else if (type == NODE_TYPE_REFLECTION_PROBE)
                    drawReflectionProbeSection(gui, static_cast<kReflectionProbe *>(obj), manager);

                // Empty objects expose the editor gizmo (shape + offset
                // transform) as an authoring aid. UI and particle objects are
                // not empty objects, so they don't get the gizmo section.
                if (type == NODE_TYPE_OBJECT && !isUiObject && !isParticleObject)
                    drawGizmoSection(gui, obj, manager);

                drawParticleSection(gui, obj, manager, dirtySections.particle);

                drawAudioListenerSection(gui, obj, manager, dirtySections.scripts);

                drawScriptsSection(gui, obj, manager, dirtySections.scripts);

                // --- Prefab Apply/Revert buttons ----------------------------
                // Shown for any node of a prefab instance (the root or a child
                // edited in the scene): "Apply" writes the instance's changes
                // back to the .prefab asset and reloads every instance, while
                // "Revert" discards them and reloads from the prefab.
                if (prefabInstanceRoot != nullptr)
                {
                    bool dirty = manager->isPrefabDirty(prefabInstanceRoot);
                    if (dirty)
                    {
                        gui->spacing();
                        gui->separator();
                        gui->spacing();

                        float btnW = (gui->getContentRegionAvail().x - 4.0f) * 0.5f;

                        // --- Apply button ---
                        {
                            gui->pushStyleColor(ImGuiCol_Button, kVec4(0.26f, 0.59f, 0.98f, 1.00f));
                            gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.26f, 0.59f, 0.98f, 0.85f));
                            if (ImGui::Button("Apply##Prefab", ImVec2(btnW, 0)))
                            {
                                // Save instance changes to the prefab source, then refresh
                                // all instances so they pick up the changes. The selected
                                // child keeps its selection across the refresh.
                                kObject *rootToApply = prefabInstanceRoot;
                                kString prefabRef = rootToApply->getPrefabRef();
                                manager->applyPrefabInstance(rootToApply);
                                manager->clearPrefabTemplateCache();
                                manager->refreshAllPrefabInstances(prefabRef);
                                if (manager->panelHierarchy)
                                    manager->panelHierarchy->refreshList();
                            }
                            gui->popStyleColor(2);
                        }

                        gui->sameLine(0, 4.0f);

                        // --- Revert button ---
                        {
                            gui->pushStyleColor(ImGuiCol_Button, kVec4(0.86f, 0.24f, 0.24f, 1.00f));
                            gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.69f, 0.19f, 0.19f, 1.00f));
                            if (ImGui::Button("Revert##Prefab", ImVec2(btnW, 0)))
                            {
                                manager->revertPrefabInstance(prefabInstanceRoot);
                                manager->clearPrefabTemplateCache();
                                if (manager->panelHierarchy)
                                    manager->panelHierarchy->refreshList();
                            }
                            gui->popStyleColor(2);
                        }

                    }
                }

                } // end !isTerrainObj (terrain shows only its icon)

            }
        }

    } // end selectedScene else

    // Flush the section-wide clipboard for the last section drawn this frame.
    endPropSection();

    gui->windowEnd();

    if (!manager->projectOpened)
        gui->endDisabled();

    // --- Tag / Layer editor modals (drawn outside the inspector window) -----
    drawTagLayerEditorModals(manager);

    // --- Terrain texture picker ---------------------------------------------
    // The terrain layer texture picker is a top-level window (with its own input
    // blocker), so it must be drawn after the Inspector window has ended.
    if (manager->panelTerrain)
        manager->panelTerrain->drawTexturePickerPopup();

    // --- Terrain foliage prefab picker --------------------------------------
    // Same reasoning: a self-managed top-level window with its own blocker.
    if (manager->panelTerrain)
        manager->panelTerrain->drawFoliagePickerPopup();
}

// ---------------------------------------------------------------------------
// Tag / Layer editor modals
// ---------------------------------------------------------------------------
static void drawListEditorModal(Manager *manager, const char *title, bool &open,
                                std::vector<std::string> &list, char *newBuf,
                                size_t newBufSize, bool (*addFn)(Manager *, const std::string &),
                                void (*removeFn)(Manager *, const std::string &),
                                bool lockFirst)
{
    if (!open) return;
    if (!ImGui::Begin(title, &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::End();
        return;
    }

    // List existing entries with a remove button (first/locked entries cannot
    // be removed). Defer removal until after the loop to avoid iterator
    // invalidation while iterating.
    int removeIndex = -1;
    int idx = 0;
    for (const auto &entry : list)
    {
        bool locked = (lockFirst && idx == 0);
        ImGui::PushID(idx);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(entry.c_str());
        if (!locked)
        {
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - 40.0f);
            if (ImGui::SmallButton("X##Remove"))
                removeIndex = idx;
        }
        else
        {
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - 120.0f);
            ImGui::TextDisabled("(built-in)");
        }
        ImGui::PopID();
        ++idx;
    }

    if (removeIndex >= 0 && removeIndex < (int)list.size())
        removeFn(manager, list[removeIndex]);

    ImGui::Separator();

    // Add a new entry.
    ImGui::SetNextItemWidth(200.0f);
    if (ImGui::InputTextWithHint("##NewEntry", "New name...", newBuf, newBufSize,
                                 ImGuiInputTextFlags_EnterReturnsTrue))
    {
        std::string name = newBuf;
        addFn(manager, name);
        newBuf[0] = '\0';
    }
    ImGui::SameLine();
    if (ImGui::Button("Add"))
    {
        std::string name = newBuf;
        addFn(manager, name);
        newBuf[0] = '\0';
    }

    ImGui::End();
}

static void drawTagLayerEditorModals(Manager *manager)
{
    drawListEditorModal(manager, "Edit Tags", manager->showTagEditor,
                        manager->tagSettings.tags, manager->newTagBuf,
                        sizeof(manager->newTagBuf),
                        [](Manager *m, const std::string &n) { return m->addTag(n); },
                        [](Manager *m, const std::string &n) { m->removeTag(n); },
                        false);

    drawListEditorModal(manager, "Edit Layers", manager->showLayerEditor,
                        manager->layerSettings.layers, manager->newLayerBuf,
                        sizeof(manager->newLayerBuf),
                        [](Manager *m, const std::string &n) { return m->addLayer(n); },
                        [](Manager *m, const std::string &n) { m->removeLayer(n); },
                        true);
}
