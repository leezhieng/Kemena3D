#include "manager.h"
#include "util.h"
#include "blend_weights.h" // shared 1D/2D blend-tree weighting (also used by the editor preview)
#include "panel_logicgraph.h" // for panelLogicGraph->notifyAssetMoved()
#include "panel_shadergraph.h" // for panelShaderGraph->getFilePath()
#include "panel_game.h" // for game-panel aspect-ratio persistence
#include "panel_particle.h" // for .particle documents (shared by scene objects + UI)
#include "panel_gui.h" // for GUI particle asset cache invalidation
#include "mainmenu.h" // for showPanel / savedWorkspaceFileName

#include <kemena/kpackage.h>
#include <kemena/kscriptbindings.h>

#include <stb/stb_image.h>
#include <stb/stb_image_write.h>
#define STB_IMAGE_RESIZE2_IMPLEMENTATION
#include <stb/stb_image_resize2.h>

#include <algorithm> // std::find, std::remove
#include <cctype>
#include <chrono>
#include <kemena/kmaterial.h>
#include <kemena/ktexture2d.h>

#include <kemena/kmesh.h>
#include <kemena/klight.h>
#include <kemena/kcamera.h>
#include <kemena/kdecal.h>
#include <kemena/klightingprobe.h>
#include <kemena/kmeshgenerator.h>
#include <kemena/kshadernode.h>
#include <kemena/kscriptgraph.h>
#include <kemena/kinputmanager.h>
#include <kemena/kcursor.h>

#include <miniaudio.h>
// Custom decoding backends provided by the Kemena3D SDK
#include "miniaudio_libvorbis.h"
#include "miniaudio_libopus.h"

#include <set>
#include <functional>
#include <ctime>
#include <cstdlib>
#include <cmath>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;

// Defined further down (next to reimportTexture) but needed by the asset scan /
// batch import above it: reads a texture's Library metadata into the converter
// options so a (re)import honours the per-texture import settings.
static ImageImportOptions imageImportOptionsFromMeta(const fs::path &metaPath,
                                                     const ImageImportOptions &base);

// Same, but from an already-parsed settings object (Library metadata merged with
// the git-tracked import settings store).
static ImageImportOptions imageImportOptionsFromJson(const nlohmann::json &mj,
                                                     const ImageImportOptions &base);

/// @brief Reads an audio asset's import settings into converter options.
///
/// @p mj is an already-parsed settings object (Library metadata merged with the
/// git-tracked store). Missing keys fall back to AudioImportOptions defaults and
/// out-of-range values are clamped so bad metadata cannot corrupt the WAV.
static AudioImportOptions audioImportOptionsFromJson(const nlohmann::json &mj)
{
    AudioImportOptions opt;
    if (!mj.is_object())
        return opt;
    opt.cropStart = mj.value("cropStart", 0.0f);
    opt.cropEnd   = mj.value("cropEnd", 0.0f);
    opt.fadeIn    = mj.value("fadeIn", 0.0f);
    opt.fadeOut   = mj.value("fadeOut", 0.0f);
    opt.volume    = mj.value("volume", 1.0f);
    opt.pitch     = mj.value("pitch", 1.0f);
    opt.normalize = mj.value("normalize", false);
    opt.cropStart = std::max(0.0f, opt.cropStart);
    opt.cropEnd   = std::max(0.0f, opt.cropEnd);
    opt.fadeIn    = std::max(0.0f, opt.fadeIn);
    opt.fadeOut   = std::max(0.0f, opt.fadeOut);
    opt.volume    = std::min(std::max(opt.volume, 0.0f), 4.0f);
    opt.pitch     = std::min(std::max(opt.pitch, 0.25f), 4.0f);
    return opt;
}

Manager::Manager(kWindow *setWindow, kWorld *setWorld, kRenderer *setRenderer)
{
    window = setWindow;
    world = setWorld;
    renderer = setRenderer;
    initialWindowTitle = window->getWindowTitle();

    try
    {
#ifdef _WIN32
        char buffer[MAX_PATH];
        DWORD len = GetModuleFileNameA(NULL, buffer, MAX_PATH);
        exePath = kString(buffer, len);
#elif __APPLE__
        char buffer[PATH_MAX];
        uint32_t size = sizeof(buffer);
        if (_NSGetExecutablePath(buffer, &size) == 0)
            exePath = fs::canonical(buffer).string();
        else
            exePath.clear();
#elif __linux__
        char buffer[PATH_MAX];
        ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        if (len != -1)
        {
            buffer[len] = '\0';
            exePath = fs::canonical(buffer).string();
        }
        else
        {
            exePath.clear();
        }
#else
        exePath = fs::current_path().string(); // fallback for unknown platforms
#endif

        if (!exePath.empty())
            baseDir = fs::path(exePath).parent_path().string();
        else
            baseDir = fs::current_path().string(); // fallback
    }
    catch (const fs::filesystem_error &e)
    {
        std::cerr << "Error resolving executable path: " << e.what() << std::endl;
        exePath.clear();
        baseDir = fs::current_path().string(); // fallback
    }

    loadRecentProjects();

    // The editor drives the named input system during Play mode so AngelScript
    // and logic-graph scripts can query getAction()/getAxis().
    inputManager = new kInputManager();
    inputManager->init();

    // Default tag / physics-layer lists (refreshed from config on project open).
    loadTagSettings();
    loadLayerSettings();
    loadCursorSettings();
}

Manager::~Manager()
{
    // A background lighting bake may still reference scene objects; cancel and
    // join it before any member (or the scene) is torn down.
    cancelLightingBakeAndWait();

    // A deferred world load may still have its JSON parse worker running. Join
    // it before any members are destroyed so the lambda cannot touch freed state.
    if (worldLoadParseThread.joinable())
        worldLoadParseThread.join();

    if (inputManager)
    {
        inputManager->shutdown();
        delete inputManager;
        inputManager = nullptr;
    }

    if (gameAudioManager)
    {
        // Stop any clips still playing and unload them, then tear down the
        // engine.  No new Play/Stop cycles can start after the destructor
        // runs, so we don't need the re-entrancy guard used in stopGameAudio.
        for (auto &entry : gameAudioEntries)
        {
            if (entry.clip)
            {
                entry.clip->stop();
                gameAudioManager->unloadAudio(entry.clip);
            }
        }
        gameAudioEntries.clear();
        for (kAudio *clip : gameAudioRetired)
        {
            if (clip)
            {
                clip->stop();
                gameAudioManager->unloadAudio(clip);
            }
        }
        gameAudioRetired.clear();
        // Detach the world's borrowed audio manager before destroying it so its
        // particle manager / scripts never hold a dangling pointer.
        if (world)
        {
            world->setAudioManager(nullptr);
            if (kScriptManager *sm = world->getScriptManager())
                sm->setAudioManager(nullptr);
        }
        gameAudioManager->shutdown();
        delete gameAudioManager;
        gameAudioManager = nullptr;
    }

    if (uiSoundManager)
    {
        for (auto &kv : uiSoundClips)
        {
            if (kv.second)
            {
                kv.second->stop();
                uiSoundManager->unloadAudio(kv.second);
            }
        }
        uiSoundClips.clear();
        uiSoundManager->shutdown();
        delete uiSoundManager;
        uiSoundManager = nullptr;
    }
}

void Manager::setIconGizmoSize(float size)
{
    if (size < 0.01f)
        size = 0.01f;
    iconGizmoSize = size;
    // Push the new size to every renderer so the editor viewport, the game
    // panel and the prefab panel all draw their node icons at the same scale.
    if (renderer)
        renderer->setIconGizmoSize(size);
    if (gameRenderer)
        gameRenderer->setIconGizmoSize(size);
    if (prefabRenderer)
        prefabRenderer->setIconGizmoSize(size);
}

void Manager::setProbeGizmoSize(float size)
{
    if (size < 0.01f)
        size = 0.01f;
    probeGizmoSize = size;
    if (renderer)
        renderer->setProbeGizmoSize(size);
    if (gameRenderer)
        gameRenderer->setProbeGizmoSize(size);
    if (prefabRenderer)
        prefabRenderer->setProbeGizmoSize(size);
}

kString Manager::getCurrentDirPath()
{
    fs::path path = projectPath;

    for (const auto &dir : currentDir)
    {
        path /= dir;
    }

    return path.string();
}

void Manager::openFolder(kString name)
{
    currentDir.push_back(name);
}

void Manager::closeFolder()
{
    if (currentDir.size() > 1)
    {
        currentDir.pop_back();
    }
}

bool Manager::newProject()
{
    // Check if project is saved
    if (!projectSaved)
    {
        showingMessageBox = true;

        auto result = pfd::message(
                          "Unsaved Changes",
                          "You have unsaved changes. Do you want to create a new project without saving?",
                          pfd::choice::yes_no,
                          pfd::icon::warning)
                          .result();

        if (result == pfd::button::no)
            return false;
    }

    // Open the New Project dialog instead of the native folder selector.
    // The dialog captures project name, directory, and create-folder preference.
    newProjectNameInput = "New Project";
    newProjectDirInput.clear();
    newProjectCreateFolder = true;
    showNewProjectDialog = true;
    return true; // dialog is now visible; actual creation happens in executeNewProject()
}

void Manager::drawNewProjectDialog()
{
    if (!showNewProjectDialog)
        return;

    ImGui::OpenPopup("New Project");
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // Fixed size modal: combining AlwaysAutoResize with widths derived from the
    // content region creates a feedback loop that grows the window every frame.
    const ImVec2 modalSize(560.0f, 320.0f);
    ImGui::SetNextWindowSize(modalSize, ImGuiCond_Appearing);

    if (!ImGui::BeginPopupModal("New Project", &showNewProjectDialog,
                                ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings))
        return;

    const float labelW = 120.0f;
    const float contentW = ImGui::GetContentRegionAvail().x;

    // --- Project Name ---
    char nameBuf[256];
    strncpy_s(nameBuf, sizeof(nameBuf), newProjectNameInput.c_str(), _TRUNCATE);
    nameBuf[sizeof(nameBuf) - 1] = '\0';
    ImGui::TextUnformatted("Project Name:");
    ImGui::SameLine(labelW);
    ImGui::SetNextItemWidth(contentW - labelW);
    if (ImGui::InputText("##projName", nameBuf, sizeof(nameBuf)))
        newProjectNameInput = nameBuf;

    ImGui::Spacing();

    // --- Directory ---
    char dirBuf[1024];
    strncpy_s(dirBuf, sizeof(dirBuf), newProjectDirInput.string().c_str(), _TRUNCATE);
    dirBuf[sizeof(dirBuf) - 1] = '\0';
    ImGui::TextUnformatted("Directory:");
    ImGui::SameLine(labelW);
    const float browseW = 24.0f;
    const float dirInputW = contentW - labelW - browseW - ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(dirInputW > 40.0f ? dirInputW : 40.0f);
    if (ImGui::InputText("##projDir", dirBuf, sizeof(dirBuf)))
        newProjectDirInput = dirBuf;

    ImGui::SameLine();
    if (ImGui::SmallButton("...##browseDir"))
    {
        auto sel = pfd::select_folder("Choose project parent directory").result();
        if (!sel.empty())
            newProjectDirInput = sel;
    }

    ImGui::Spacing();

    // --- Create Project Folder checkbox ---
    ImGui::Checkbox("Create Project Folder", &newProjectCreateFolder);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("  When checked, a subfolder matching the project name will be created.");
    ImGui::TextDisabled("  When unchecked, the selected directory is used directly.");
    ImGui::PopTextWrapPos();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // --- Preview path ---
    if (!newProjectNameInput.empty() && !newProjectDirInput.empty())
    {
        fs::path previewPath = newProjectDirInput;
        if (newProjectCreateFolder)
            previewPath /= newProjectNameInput;
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("  Project will be created at: %s", previewPath.string().c_str());
        ImGui::PopTextWrapPos();
    }

    ImGui::Spacing();

    // --- Buttons ---
    bool canCreate = !newProjectNameInput.empty() && !newProjectDirInput.empty()
                     && fs::exists(newProjectDirInput) && fs::is_directory(newProjectDirInput);

    if (!canCreate)
        ImGui::BeginDisabled();

    if (ImGui::Button("Create", ImVec2(120, 0)))
    {
        if (executeNewProject(newProjectNameInput, newProjectDirInput, newProjectCreateFolder))
        {
            ImGui::CloseCurrentPopup();
            showNewProjectDialog = false;
        }
    }

    if (!canCreate)
        ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0)))
    {
        ImGui::CloseCurrentPopup();
        showNewProjectDialog = false;
    }

    ImGui::EndPopup();
}

bool Manager::executeNewProject(const kString& name, const fs::path& dir, bool createFolder)
{
    if (name.empty() || dir.empty())
        return false;

    if (!fs::exists(dir) || !fs::is_directory(dir))
    {
        kString msg = "Directory does not exist:\n" + dir.string();
        pfd::message("Invalid Directory", msg, pfd::choice::ok, pfd::icon::warning).result();
        return false;
    }

    fs::path fullPath;
    if (createFolder)
    {
        fullPath = dir / name;

        // Check if the project folder already exists
        if (fs::exists(fullPath))
        {
            kString msg = "A folder named \"" + name + "\" already exists in:\n"
                        + dir.string() + "\n\nPlease choose a different project name or directory.";
            pfd::message("Folder Exists", msg, pfd::choice::ok, pfd::icon::warning).result();
            return false;
        }
    }
    else
    {
        fullPath = dir;
    }

    std::error_code ec;

    // Create required subfolders
    fs::create_directories(fullPath / "Assets", ec);
    fs::create_directories(fullPath / "Library", ec);
    fs::create_directories(fullPath / "Library" / "Metadata", ec);
    fs::create_directories(fullPath / "Library" / "Thumbnails", ec);
    fs::create_directories(fullPath / "Library" / "ImportedAssets", ec);
    fs::create_directories(fullPath / "Config", ec);

    // Save project name into Config/project.json
    projectName = name;
    projectOpened = true;
    projectSaved = false;
    refreshWindowTitle();

    if (!renderer->getEnableObjectPicking())
        renderer->setEnableObjectPicking(true);

    projectPath = fullPath;
    kemena::setCinematicBasePath(projectPath.string());
    kemena::setParticleAssetBasePath(projectPath.string());
    currentDir.clear();
    currentDir.push_back("Assets");

    // Load this project's workspace layout (falls back to the default).
    loadProjectWorkspace();

    // A brand-new project has no previously focused panel to restore.
    lastFocusedPanel = FocusedPanel::None;
    restoreFocusWindow.clear();
    restoreFocusFrames = 0;

    // Save the project name to config immediately
    saveProjectConfig();

    // Initialize publish settings with the project name
    publishSettings = PublishSettings();
    for (int i = 0; i < 4; ++i)
    {
        publishSettings.platforms[i].gameName = name;
        publishSettings.platforms[i].title = name;
    }
    savePublishSettings();

    // Initialize tag / physics-layer settings with sensible defaults.
    loadTagSettings();
    loadLayerSettings();
    saveTagSettings();
    saveLayerSettings();
    loadCursorSettings();

    // Clear any previously opened world and start fresh.
    resetToFreshWorld();

    // Reset the game panel to its default aspect ratio for the new project.
    loadGamePanelSettings();

    checkAssetChange();

    if (panelProject != nullptr)
    {
        panelProject->clearSelection();
        panelProject->refreshTreeList();
        panelProject->refreshThumbnailList();
    }

    addRecentProject(projectPath.string());

    kString msg = "Project created at: " + fullPath.string();
    pfd::message("Success", msg, pfd::choice::ok, pfd::icon::info).result();

    return true;
}

bool Manager::openProject()
{
    showingMessageBox = true;

    // Check if project is saved
    if (!projectSaved)
    {
        auto result = pfd::message(
                          "Unsaved Changes",
                          "You have unsaved changes. Do you want to open a new project without saving?",
                          pfd::choice::yes_no,
                          pfd::icon::warning)
                          .result();

        if (result == pfd::button::no)
            return false;
    }

    auto path = pfd::select_folder("Select project folder").result();

    if (path.empty())
    {
        return false;
    }

    if (!fs::exists(path) || !fs::is_directory(path))
    {
        kString msg = "Directory does not exist:\n" + path;

        pfd::message(
            "Invalid Directory", // title
            msg,                 // message
            pfd::choice::ok,     // only an OK button
            pfd::icon::warning   // warning icon
            )
            .result();

        return false;
    }

    fs::path fullPath = fs::path(path);

    fs::path assetsPath = fullPath / "Assets";
    fs::path libraryPath = fullPath / "Library";
    fs::path configPath = fullPath / "Config";

    if (!(fs::exists(assetsPath) && fs::exists(libraryPath) && fs::exists(configPath)))
    {
        kString msg = "Failed to open project. Invalid directory structure.\n";

        pfd::message(
            "Invalid Directory", // title
            msg,                 // message
            pfd::choice::ok,     // only an OK button
            pfd::icon::warning   // warning icon
            )
            .result();

        return false;
    }

    // Open project successful

    // Extract the folder name, but prefer the saved project name if available.
    projectName = fullPath.filename().string();
    {
        fs::path cfgFile = fullPath / "Config" / "project.json";
        if (fs::exists(cfgFile))
        {
            try
            {
                std::ifstream cf(cfgFile);
                json cfg;
                cf >> cfg;
                if (cfg.contains("project_name") && cfg["project_name"].is_string())
                {
                    kString savedName = cfg["project_name"].get<kString>();
                    if (!savedName.empty())
                        projectName = savedName;
                }
                // Restore the saved node-gizmo icon size.
                if (cfg.contains("icon_gizmo_size"))
                    setIconGizmoSize(cfg.value("icon_gizmo_size", 0.5f));
                if (cfg.contains("probe_gizmo_size"))
                    setProbeGizmoSize(cfg.value("probe_gizmo_size", 0.5f));
            }
            catch (...) {}
        }
    }
    projectOpened = true;
    projectSaved = false;
    refreshWindowTitle();

    if (!renderer->getEnableObjectPicking())
        renderer->setEnableObjectPicking(true);

    projectPath = path;
    kemena::setCinematicBasePath(projectPath.string());
    kemena::setParticleAssetBasePath(projectPath.string());
    currentDir.clear();
    currentDir.push_back("Assets");

    // Load this project's workspace layout (falls back to the default).
    loadProjectWorkspace();

    // Create other essential folders if don't exist
    std::error_code ec;

    fs::create_directories(fullPath / "Assets", ec);
    fs::path metadataPath = fullPath / "Library" / "Metadata";
    if (!(fs::exists(metadataPath)))
        fs::create_directories(fullPath / "Library" / "Metadata", ec);

    fs::path thumbnailsPath = fullPath / "Library" / "Thumbnails";
    if (!(fs::exists(thumbnailsPath)))
        fs::create_directories(fullPath / "Library" / "Thumbnails", ec);

    fs::path importedAssetsPath = fullPath / "Library" / "ImportedAssets";
    if (!(fs::exists(importedAssetsPath)))
        fs::create_directories(fullPath / "Library" / "ImportedAssets", ec);

    // TODO: check project config file
    // Need this to false to check assets
    showingMessageBox = false;
    checkAssetChange();

    if (panelProject != nullptr)
    {
        panelProject->clearSelection();
        panelProject->refreshTreeList();
        panelProject->refreshThumbnailList();
    }

    // If a previous session recorded a last-opened world, load it now.
    // Otherwise start with a fresh default world.
    {
        fs::path last = loadLastWorldPath();
        if (!last.empty())
            requestLoadWorld(last.string());
        else
            resetToFreshWorld();
    }

    // Restore the game panel's aspect-ratio selection recorded in this project.
    loadGamePanelSettings();

    // Native OS cursor definitions (also registers them with the SDK cursor manager).
    loadCursorSettings();

    // Continue in the panel that had focus when the project was last saved.
    loadEditorFocusSettings();

    addRecentProject(projectPath.string());

    return true;
}

bool Manager::openProjectFromPath(const kString &path)
{
    if (path.empty())
        return false;

    fs::path fullPath = fs::path(path);

    if (!fs::exists(fullPath) || !fs::is_directory(fullPath))
        return false;

    if (!(fs::exists(fullPath / "Assets") &&
          fs::exists(fullPath / "Library") &&
          fs::exists(fullPath / "Config")))
        return false;

    projectName = fullPath.filename().string();
    // Prefer the saved project name from config if available.
    {
        fs::path cfgFile = fullPath / "Config" / "project.json";
        if (fs::exists(cfgFile))
        {
            try
            {
                std::ifstream cf(cfgFile);
                json cfg;
                cf >> cfg;
                if (cfg.contains("project_name") && cfg["project_name"].is_string())
                {
                    kString savedName = cfg["project_name"].get<kString>();
                    if (!savedName.empty())
                        projectName = savedName;
                }
                // Restore the saved node-gizmo icon size.
                if (cfg.contains("icon_gizmo_size"))
                    setIconGizmoSize(cfg.value("icon_gizmo_size", 0.5f));
                if (cfg.contains("probe_gizmo_size"))
                    setProbeGizmoSize(cfg.value("probe_gizmo_size", 0.5f));
            }
            catch (...) {}
        }
    }
    projectOpened = true;
    projectSaved = false;
    refreshWindowTitle();

    if (!renderer->getEnableObjectPicking())
        renderer->setEnableObjectPicking(true);

    projectPath = path;
    kemena::setCinematicBasePath(projectPath.string());
    kemena::setParticleAssetBasePath(projectPath.string());
    currentDir.clear();
    currentDir.push_back("Assets");

    // Load this project's workspace layout (falls back to the default).
    loadProjectWorkspace();

    // Load project-level tag / physics-layer settings.
    loadTagSettings();
    loadLayerSettings();
    loadCursorSettings();

    std::error_code ec;
    fs::create_directories(fullPath / "Assets", ec);

    if (!fs::exists(fullPath / "Library" / "Metadata"))
        fs::create_directories(fullPath / "Library" / "Metadata", ec);
    if (!fs::exists(fullPath / "Library" / "Thumbnails"))
        fs::create_directories(fullPath / "Library" / "Thumbnails", ec);
    if (!fs::exists(fullPath / "Library" / "ImportedAssets"))
        fs::create_directories(fullPath / "Library" / "ImportedAssets", ec);

    showingMessageBox = false;
    checkAssetChange();

    if (panelProject != nullptr)
    {
        panelProject->clearSelection();
        panelProject->refreshTreeList();
        panelProject->refreshThumbnailList();
    }

    // Auto-load the previously-opened world for this project (if any).
    // Otherwise start with a fresh default world.
    {
        fs::path last = loadLastWorldPath();
        if (!last.empty())
            requestLoadWorld(last.string());
        else
            resetToFreshWorld();
    }

    // Restore the game panel's aspect-ratio selection recorded in this project.
    loadGamePanelSettings();

    // Continue in the panel that had focus when the project was last saved.
    loadEditorFocusSettings();

    addRecentProject(path);

    return true;
}

void Manager::loadRecentProjects()
{
    fs::path configFile = fs::path(baseDir) / "recent_projects.json";
    if (!fs::exists(configFile))
        return;

    try
    {
        std::ifstream f(configFile);
        json j = json::parse(f);
        recentProjects.clear();
        // Filter out empties, duplicates and paths that no longer exist —
        // older builds occasionally recorded a blank entry when project
        // creation was interrupted, and folders can be moved/deleted between
        // sessions.
        std::set<kString> seen;
        for (auto &entry : j["projects"])
        {
            kString p = entry.get<std::string>();
            if (p.empty() || !seen.insert(p).second)
                continue;
            if (!fs::exists(p))
                continue;
            recentProjects.push_back(std::move(p));
        }
    }
    catch (...)
    {
    }
}

void Manager::saveRecentProjects()
{
    fs::path configFile = fs::path(baseDir) / "recent_projects.json";

    try
    {
        json j;
        j["projects"] = recentProjects;
        std::ofstream f(configFile);
        f << j.dump(4);
    }
    catch (...)
    {
    }
}

void Manager::addRecentProject(const kString &path)
{
    if (path.empty())
        return;

    // Copy first: callers (the splash) frequently pass a reference straight
    // out of `recentProjects` — erase() below would otherwise invalidate the
    // referent, and the subsequent insert() would read garbage and store an
    // empty / corrupted entry. That's why the list went empty after opening
    // a recent project.
    kString p = path;

    auto it = std::find(recentProjects.begin(), recentProjects.end(), p);
    if (it != recentProjects.end())
        recentProjects.erase(it);

    recentProjects.insert(recentProjects.begin(), p);

    if (recentProjects.size() > 8)
        recentProjects.resize(8);

    saveRecentProjects();
}

// ===========================================================================
// Git-tracked import settings store (Config/import_settings.json)
// ===========================================================================
//
// Per-asset import settings used to live only in Library/Metadata/<uuid>.json.
// Library/ is a regenerable cache: most projects gitignore it outright, and even
// where Metadata/ is committed the scan below used to delete a mesh's metadata
// whenever its thumbnail was missing — which is *always* the case right after a
// fresh checkout, because Thumbnails/ is gitignored. The mesh was then re-imported
// from scratch and every setting (FBX scale, tangents, animation import, texture
// options) silently reverted to its default whenever the project was moved
// between machines through git.
//
// This store is the durable, path-keyed copy of that information. It is keyed by
// the asset's path relative to Assets/ (not by UUID, which is volatile) and lives
// in Config/, so it survives a wiped Library/, a regenerated Library/assets.json
// (which mints fresh UUIDs and would otherwise dangle every scene reference) and
// any UUID change for the same file on disk.

/// Keys that describe the import pipeline rather than user-chosen settings; they
/// are never copied between the Library metadata and the store.
static const char *const kSettingsBookkeepingKeys[] = {
    "uuid", "type", "last_change", "src_checksum", "src_path", "src_file",
    "dest_path", "dest_file"};

/// @brief Reads a JSON object from @p path; returns an empty object on failure.
static json readJsonObjectFile(const fs::path &path)
{
    if (path.empty() || !fs::exists(path))
        return json::object();
    try
    {
        std::ifstream f(path);
        json j;
        f >> j;
        return j.is_object() ? j : json::object();
    }
    catch (...)
    {
        return json::object();
    }
}

/// @brief Extracts the user-chosen import settings from a metadata / store entry.
static json settingsFromEntry(const json &entry)
{
    json settings = json::object();
    if (!entry.is_object())
        return settings;

    for (auto it = entry.begin(); it != entry.end(); ++it)
    {
        bool bookkeeping = false;
        for (const char *key : kSettingsBookkeepingKeys)
        {
            if (it.key() == key)
            {
                bookkeeping = true;
                break;
            }
        }
        if (!bookkeeping)
            settings[it.key()] = it.value();
    }
    return settings;
}

/// @brief Copies every key of @p settings that @p target does not define yet.
///
/// Existing values win: the Library metadata is the copy the inspector edits,
/// the store only fills gaps the cache has lost.
static bool mergeMissingSettings(json &target, const json &settings)
{
    if (!target.is_object() || !settings.is_object())
        return false;

    bool changed = false;
    for (auto it = settings.begin(); it != settings.end(); ++it)
    {
        if (!target.contains(it.key()))
        {
            target[it.key()] = it.value();
            changed = true;
        }
    }
    return changed;
}

fs::path Manager::importSettingsStorePath() const
{
    return projectPath / "Config" / "import_settings.json";
}

void Manager::loadImportSettingsStore()
{
    importSettingsStore = json::object();
    importSettingsStore["version"] = 1;
    importSettingsStore["assets"] = json::object();
    importSettingsStoreDirty = false;
    importSettingsStoreLoaded = true;

    json stored;
    if (!projectPath.empty())
        stored = readJsonObjectFile(importSettingsStorePath());
    if (stored.empty())
        return;

    importSettingsStore = std::move(stored);
    if (!importSettingsStore.contains("version"))
        importSettingsStore["version"] = 1;
    if (!importSettingsStore.contains("assets") || !importSettingsStore["assets"].is_object())
        importSettingsStore["assets"] = json::object();
}

void Manager::saveImportSettingsStore()
{
    if (projectPath.empty())
        return;

    fs::path path = importSettingsStorePath();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);

    std::ofstream f(path);
    if (!f)
    {
        std::cerr << "Failed to write import settings store: " << path << "\n";
        return;
    }
    f << importSettingsStore.dump(4);
    importSettingsStoreDirty = false;
}

json *Manager::findStoredImportSettings(const kString &relativePath)
{
    if (!importSettingsStoreLoaded)
        loadImportSettingsStore();
    if (relativePath.empty() || !importSettingsStore.contains("assets"))
        return nullptr;

    json &assets = importSettingsStore["assets"];
    if (!assets.is_object())
        return nullptr;

    auto it = assets.find(relativePath);
    if (it == assets.end() || !it->is_object())
        return nullptr;
    return &(*it);
}

json &Manager::upsertStoredImportSettings(const kString &relativePath)
{
    if (!importSettingsStoreLoaded)
        loadImportSettingsStore();
    if (!importSettingsStore.contains("assets") || !importSettingsStore["assets"].is_object())
        importSettingsStore["assets"] = json::object();

    json &assets = importSettingsStore["assets"];
    if (!assets.contains(relativePath) || !assets[relativePath].is_object())
        assets[relativePath] = json::object();
    return assets[relativePath];
}

kString Manager::relativeAssetPath(const fs::path &assetPath) const
{
    if (projectPath.empty() || assetPath.empty())
        return kString();

    std::error_code ec;
    fs::path rel = fs::relative(assetPath, projectPath / "Assets", ec);
    if (ec)
        return kString();
    return rel.generic_string();
}

json Manager::assetSettingsFor(const kString &uuid, const fs::path &srcPath)
{
    json settings = json::object();
    if (!uuid.empty())
        settings = settingsFromEntry(readJsonObjectFile(projectPath / "Library" / "Metadata" / (uuid + ".json")));

    // Library/ is a regenerable cache, so its metadata can be missing entirely or
    // (for projects imported before this store existed) stripped of the user's
    // settings. Fill every gap from the committed, path-keyed store.
    if (json *stored = findStoredImportSettings(relativeAssetPath(srcPath)))
        mergeMissingSettings(settings, settingsFromEntry(*stored));
    return settings;
}

std::vector<BoneMaskGroup> Manager::getMeshMaskGroups(const kString &meshUuid)
{
    std::vector<BoneMaskGroup> groups;
    if (meshUuid.empty())
        return groups;

    fs::path srcPath;
    auto fit = fileMap.find(meshUuid);
    if (fit != fileMap.end())
        srcPath = projectPath / "Assets" / fit->second.path;

    json settings = assetSettingsFor(meshUuid, srcPath);
    if (!settings.contains("boneMasks") || !settings["boneMasks"].is_array())
        return groups;

    for (const auto &g : settings["boneMasks"])
    {
        if (!g.is_object())
            continue;

        BoneMaskGroup grp;
        grp.name = g.value("name", std::string());
        if (grp.name.empty())
            continue;

        if (g.contains("bones") && g["bones"].is_array())
            for (const auto &b : g["bones"])
                if (b.is_string())
                    grp.bones.push_back(b.get<std::string>());

        groups.push_back(std::move(grp));
    }
    return groups;
}

void Manager::publishImportSettings(const kString &uuid, const nlohmann::json &meta)
{
    auto fit = fileMap.find(uuid);
    if (fit == fileMap.end())
        return;

    json &entry = upsertStoredImportSettings(fit->second.path);
    json updated = settingsFromEntry(meta);
    updated["uuid"] = uuid;
    updated["type"] = fit->second.type;
    updated["checksum"] = fit->second.checksum;
    if (entry != updated)
        entry = updated;

    // Write through immediately: the store is the only copy of these settings
    // that is guaranteed to travel with the project through git.
    saveImportSettingsStore();
}

void Manager::remapImportSettingsStorePath(const fs::path &oldPath, const fs::path &newPath)
{
    kString oldRel = relativeAssetPath(oldPath);
    kString newRel = relativeAssetPath(newPath);
    if (oldRel.empty() || newRel.empty() || oldRel == newRel)
        return;

    if (!importSettingsStoreLoaded)
        loadImportSettingsStore();

    json &assets = importSettingsStore["assets"];
    auto it = assets.find(oldRel);
    if (it == assets.end())
        return;

    assets[newRel] = *it;
    assets.erase(it);
    importSettingsStoreDirty = true;
    saveImportSettingsStore();
}

void Manager::checkAssetChange()
{
    if (projectOpened && !showingMessageBox)
    {
        bool anyChanges = false;
        fileMap.clear();
        importTasks.clear();
        // Drop cached raw shaders / textures so edited assets are recompiled /
        // reloaded on next material build. (Old entries may still be referenced
        // by live materials, so we don't free them here — just stop reusing them.)
        shaderCache.clear();
        textureCache.clear();
        ++textureReloadGeneration;
        fs::path libraryFolder = projectPath / "Library";
        fs::path assetsJsonFile = libraryFolder / "assets.json";
        fs::path assetsPath = projectPath / "Assets";

        // Identity (UUID/type) and import settings of every asset also live in
        // Config/import_settings.json; see the block above checkAssetChange().
        loadImportSettingsStore();

        // Check whether assets.json exist or not
        try
        {
            if (!fs::exists(libraryFolder))
            {
                fs::create_directories(libraryFolder);
                std::cout << "Created Library folder: " << libraryFolder << "\n";
            }

            if (!fs::exists(assetsJsonFile))
            {
                json j;
                j["files"] = json::array();

                std::ofstream ofs(assetsJsonFile);
                ofs << j.dump(4); // pretty print
                ofs.close();

                std::cout << "Created assets.json at: " << assetsJsonFile << "\n";
            }
            else
            {
                std::cout << "assets.json already exists.\n";
            }
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error: " << e.what() << "\n";
            return;
        }

        // Read assets.json
        // Check whether the files exist or not
        json j;
        // Check if file is empty
        if (fs::is_empty(assetsJsonFile))
        {
            std::cout << "assets.json is empty, reinitializing...\n";
            j["files"] = json::array();

            std::ofstream ofs(assetsJsonFile);
            ofs << j.dump(4);
            ofs.close();
        }
        else
        {
            std::ifstream ifs(assetsJsonFile);
            try
            {
                ifs >> j;
            }
            catch (const std::exception &e)
            {
                std::cerr << "Failed to parse assets.json: " << e.what() << "\n";
                j["files"] = json::array(); // reset to valid state
            }
        }

        if (!j.contains("files") || !j["files"].is_array())
        {
            std::cerr << "Invalid assets.json format\n";
            return;
        }

        if (!j["files"].empty())
        {
            for (auto it = j["files"].begin(); it != j["files"].end();)
            {
                kString uuid = (*it)["uuid"].get<kString>();
                kString relativePath = (*it)["name"].get<kString>();
                kString checksum = (*it).value("checksum", "");
                kString type = (*it)["type"].get<kString>();

                fs::path filePath = assetsPath / relativePath;

                if (!fs::exists(filePath))
                {
                    std::cout << "Missing: " << relativePath << " (removed from list)\n";
                    it = j["files"].erase(it);
                    anyChanges = true;

                    // Delete metadata, thumbnail and imported asset?

                    // Delete metadata
                    fs::path metadataFile = libraryFolder / "Metadata" / (uuid + ".json");
                    if (fs::exists(metadataFile))
                    {
                        try
                        {
                            if (fs::remove(metadataFile))
                            {
                                std::cout << "Deleted file: " << metadataFile << "\n";
                            }
                            else
                            {
                                std::cout << "Failed to delete file (unknown reason): " << metadataFile << "\n";
                            }
                        }
                        catch (const fs::filesystem_error &e)
                        {
                            std::cerr << "Error deleting file: " << e.what() << "\n";
                        }
                    }
                    else
                    {
                        std::cout << "File does not exist: " << metadataFile << "\n";
                    }

                    // Delete imported assets and thumbnail
                    kString assetExt;
                    if (type == "mesh")
                        assetExt = ".glb";
                    else if (type == "image")
                        assetExt = ".dds";

                    auto tryDelete = [](const fs::path &p)
                    {
                        if (!fs::exists(p))
                            return;
                        try
                        {
                            fs::remove(p);
                            std::cout << "Deleted: " << p << "\n";
                        }
                        catch (const fs::filesystem_error &e)
                        {
                            std::cerr << "Error deleting: " << e.what() << "\n";
                        }
                    };

                    if (!assetExt.empty())
                        tryDelete(libraryFolder / "ImportedAssets" / (uuid + assetExt));
                    else if (type == "audio")
                    {
                        // Audio files keep their original extension; scan for any match.
                        for (const char* ext : {".wav", ".ogg", ".mp3", ".flac"})
                        {
                            fs::path cand = libraryFolder / "ImportedAssets" / (uuid + ext);
                            if (fs::exists(cand))
                                { tryDelete(cand); break; }
                        }
                    }

                    tryDelete(libraryFolder / "Thumbnails" / (uuid + ".png"));

                    continue;
                }

                // Fill struct and store in map
                FileInfo info{relativePath, checksum, type};
                fileMap[uuid] = info;

                ++it;
            }
        }

        // Build a reverse lookup from path -> uuid for convenience
        uuidMap.clear();
        for (const auto &[uuid, info] : fileMap)
            uuidMap[info.path] = uuid;

        // Check all files in the Assets folder
        for (auto &p : fs::recursive_directory_iterator(assetsPath))
        {
            if (!p.is_regular_file())
                continue;

            kString relativePath = fs::relative(p.path(), assetsPath).generic_string();
            kString checksum = generateFileChecksum(p.path().string());

            kString fileUuid;
            kString fileType;
            bool needImport = false;

            // Check with assets.json
            auto it = uuidMap.find(relativePath);
            if (it == uuidMap.end())
            {
                // New file — or an existing asset whose Library walked away (fresh
                // clone, `git clean`, regenerated assets.json). Reuse the UUID the
                // settings store recorded for this path whenever it is free: scenes
                // reference assets by UUID, so minting a new one would dangle every
                // mesh, material, animation and prefab using this file.
                json *stored = findStoredImportSettings(relativePath);
                kString storedUuid = stored ? stored->value("uuid", kString()) : kString();
                const bool canRestoreUuid = !storedUuid.empty() &&
                                            fileMap.find(storedUuid) == fileMap.end();

                kString uuid = canRestoreUuid ? storedUuid : generateUuid();
                kString type = checkAssetType(p.path());

                if (canRestoreUuid)
                    std::cout << "Restored asset UUID from import settings store: "
                              << relativePath << " -> " << uuid << "\n";

                fileUuid = uuid;
                fileType = type;
                needImport = true; // Need import

                FileInfo info{relativePath, checksum, type};
                fileMap[uuid] = info;
                uuidMap[relativePath] = uuid;

                json newEntry =
                    {
                        {"name", relativePath},
                        {"uuid", uuid},
                        {"checksum", checksum},
                        {"type", type}};
                j["files"].push_back(newEntry);

                std::cout << "New file added: " << relativePath << "\n";
            }
            else
            {
                // Existing file, check checksum
                kString uuid = it->second;
                FileInfo &info = fileMap[uuid];

                fileUuid = uuid;
                fileType = info.type;

                // Legacy projects recorded .cinematic files with the generic
                // "animation" type, but the Cinematic asset picker ("Select
                // Cinematic") and the script cinematic-reference drop target
                // only list type == "cinematic". Heal the stale entry in place
                // (fileMap + assets.json) so existing projects find their
                // cinematics without deleting assets.json.
                if (info.type == "animation" &&
                    p.path().extension() == ".cinematic")
                {
                    info.type = "cinematic";
                    fileType = "cinematic";
                    anyChanges = true;
                    for (auto &entry : j["files"])
                    {
                        if (entry["uuid"] == uuid)
                        {
                            entry["type"] = "cinematic";
                            break;
                        }
                    }
                }

                // Different checksum
                if (info.checksum != checksum)
                {
                    std::cout << "File changed: " << relativePath << "\n";
                    info.checksum = checksum;
                    needImport = true; // Need import

                    // New content deserves a fresh attempt (and a fresh error).
                    failedImports.erase(uuid);

                    // Update JSON as well
                    for (auto &entry : j["files"])
                    {
                        if (entry["uuid"] == uuid)
                        {
                            entry["checksum"] = checksum;
                            break;
                        }
                    }
                }
            }

            if (!fileUuid.empty() && !fileType.empty())
            {
                // Determine dest extension
                kString uuidExt;
                if (fileType == "mesh")
                    uuidExt = ".glb";
                else if (fileType == "image")
                    uuidExt = ".dds";

                fs::path srcFullPath = assetsPath / relativePath;

                if (fileType == "audio")
                    uuidExt = ".wav"; // always transcode to 16-bit PCM WAV
                fs::path destDir = libraryFolder / "ImportedAssets";
                fs::path destFile = destDir / (fileUuid + uuidExt);
                fs::path thumbnailPath = libraryFolder / "Thumbnails" / (fileUuid + ".png");
                fs::path metaPath = libraryFolder / "Metadata" / (fileUuid + ".json");

                // Durable copy of this asset's identity + settings, keyed by path.
                json *storedEntry = findStoredImportSettings(relativePath);

                // Image importer migration: when the encoder's output format
                // changes (kImageImporterVersion), re-import the .dds so existing
                // projects pick up the fix without a manual re-import. The new
                // version is stamped immediately so a later scan won't loop.
                if (fileType == "image" && !needImport && fs::exists(metaPath))
                {
                    try
                    {
                        std::ifstream vf(metaPath);
                        nlohmann::json vj;
                        vf >> vj;
                        if (vj.is_object() &&
                            vj.value("importerVersion", 1) < kImageImporterVersion)
                        {
                            std::cout << "Re-importing image (importer v" << kImageImporterVersion
                                      << "): " << relativePath << "\n";
                            vj["importerVersion"] = kImageImporterVersion;
                            std::ofstream vw(metaPath);
                            if (vw)
                                vw << vj.dump(4);
                            needImport = true;
                        }
                    }
                    catch (...)
                    {
                        // Unreadable metadata — treat as current and leave it alone.
                    }
                }

                // Write / overwrite metadata whenever it's missing or the file changed.
                // Preserve any existing user-chosen import settings (scaleFactor,
                // tangents, importAnimation, etc.) so a source change or a fresh
                // re-import on another machine doesn't silently reset them.
                if (!fs::exists(metaPath) || needImport)
                {
                    nlohmann::json meta;
                    if (fs::exists(metaPath))
                    {
                        try
                        {
                            std::ifstream existing(metaPath);
                            existing >> meta;
                            if (!meta.is_object())
                                meta = nlohmann::json::object();
                        }
                        catch (...)
                        {
                            meta = nlohmann::json::object();
                        }
                    }

                    // Restore settings a wiped / orphaned Library cache lost. Keys
                    // the metadata already defines stay untouched — it is the copy
                    // the inspector edits, the store only fills the gaps.
                    if (storedEntry)
                        mergeMissingSettings(meta, settingsFromEntry(*storedEntry));

                    meta["type"] = fileType;
                    meta["last_change"] = static_cast<int64_t>(std::time(nullptr));
                    meta["src_checksum"] = checksum;
                    meta["src_path"] = fs::relative(srcFullPath.parent_path(), projectPath).generic_string();
                    meta["src_file"] = srcFullPath.filename().generic_string();
                    meta["dest_path"] = fs::relative(destDir, projectPath).generic_string();
                    meta["dest_file"] = fileUuid + uuidExt;
                    if (fileType == "image")
                        meta["importerVersion"] = kImageImporterVersion;

                    std::ofstream mf(metaPath);
                    if (mf)
                    {
                        mf << meta.dump(4);
                        mf.close();
                    }
                    else
                        std::cerr << "Failed to write metadata: " << metaPath << "\n";
                }

                // Mirror the metadata into the git-tracked store: the entry holds
                // the asset's identity (UUID/type/checksum) plus a copy of the
                // settings, so a project moved between machines can be restored
                // without relying on the Library cache at all.
                json assetSettings = settingsFromEntry(readJsonObjectFile(metaPath));
                bool metadataLostSettings = false;
                if (storedEntry)
                    metadataLostSettings = mergeMissingSettings(assetSettings, settingsFromEntry(*storedEntry));

                // The metadata still exists but no longer holds some of the settings
                // the store knows about (that is exactly the state the old
                // thumbnail-missing deletion left behind). Write them back so the
                // inspector and any import that reads the file directly see them too.
                if (metadataLostSettings)
                {
                    json repaired = readJsonObjectFile(metaPath);
                    mergeMissingSettings(repaired, settingsFromEntry(*storedEntry));
                    std::ofstream rf(metaPath);
                    if (rf)
                    {
                        rf << repaired.dump(4);
                        std::cout << "Restored import settings for: " << relativePath << "\n";
                    }
                }

                {
                    json &entry = upsertStoredImportSettings(relativePath);
                    json updated = assetSettings;
                    updated["uuid"] = fileUuid;
                    updated["type"] = fileType;
                    updated["checksum"] = checksum;
                    if (entry != updated)
                    {
                        entry = updated;
                        importSettingsStoreDirty = true;
                    }
                }

                // Queue conversion if imported asset is missing or source changed.
                // Only mesh/image produce a file in ImportedAssets (uuidExt set).
                // Materials and other types have no imported file, so testing
                // destFile here would be testing "ImportedAssets/<uuid>" with no
                // extension — which never exists — and would spuriously force a
                // re-import (and thumbnail regen) on every focus/scan.
                if (!uuidExt.empty() && !fs::exists(destFile))
                    needImport = true;

                // If the thumbnail is missing, force a re-import/re-generation.
                if (!fs::exists(thumbnailPath))
                {
                    if (fileType == "mesh" && !uuidExt.empty())
                    {
                        // Drop only the cached .glb (it is regenerable) to force a
                        // re-import. The metadata is deliberately kept: it carries
                        // the user's import settings, and deleting it here — as this
                        // used to — is what reset every mesh's scale/tangents/
                        // animation back to the defaults after a project move, since
                        // Thumbnails/ is gitignored and therefore always missing in a
                        // fresh checkout.
                        auto tryRemove = [](const fs::path &p)
                        {
                            if (!fs::exists(p))
                                return;
                            std::error_code ec;
                            fs::remove(p, ec);
                            if (!ec)
                                std::cout << "Removed stale Library file: " << p << "\n";
                            else
                                std::cerr << "Failed to remove: " << p << " (" << ec.message() << ")\n";
                        };
                        tryRemove(destFile);
                        needImport = true;
                    }
                    else if (fileType == "image" && fs::exists(srcFullPath) && !needImport)
                    {
                        // For images, just queue a thumbnail generation from the source file.
                        thumbnailQueue.push_back({fileUuid, srcFullPath, thumbnailPath, "image"});
                        anyChanges = true;
                    }
                }

                if (needImport && (fileType == "mesh" || fileType == "image" || fileType == "audio"))
                {
                    // Don't retry (or re-log) an import that already failed for this
                    // exact source content. Without this, a file the importer cannot
                    // read — an FBX predating the FBX 2011 DOM, say — would fail again
                    // on every scan, because the failure is what keeps its thumbnail
                    // missing. Editing the source or clicking Reimport clears this.
                    auto failed = failedImports.find(fileUuid);
                    if (failed != failedImports.end() && failed->second == checksum)
                    {
                        // Known-bad content: leave the asset listed without a thumbnail.
                    }
                    else
                    {
                        std::cout << srcFullPath << " -> " << destFile << "\n";
                        ImportTask task{srcFullPath, destFile, fileType, fileUuid, thumbnailPath, false, false};
                        // Snapshot the settings here (main thread, metadata already
                        // repaired above) so the worker thread never has to fall back
                        // to the importer's defaults.
                        task.settings = assetSettings;
                        importTasks.push_back(std::move(task));
                        anyChanges = true;
                    }
                }

                if (fileType == "material" && (!fs::exists(thumbnailPath) || needImport))
                {
                    if (fs::exists(thumbnailPath))
                        fs::remove(thumbnailPath);
                    thumbnailQueue.push_back({fileUuid, srcFullPath, thumbnailPath, "material"});
                    anyChanges = true;
                }

                if (fileType == "audio" && (!fs::exists(thumbnailPath) || needImport))
                {
                    if (fs::exists(thumbnailPath))
                        fs::remove(thumbnailPath);
                    thumbnailQueue.push_back({fileUuid, srcFullPath, thumbnailPath, "audio"});
                    anyChanges = true;
                }
            }
        }

        // Save back
        std::ofstream out(assetsJsonFile);
        out << j.dump(4);
        std::cout << "assets.json updated.\n";

        // Persist the store only when it actually changed, so an ordinary scan
        // (which runs on every focus change) does not touch the file mtime — and
        // therefore git status — for nothing.
        if (importSettingsStoreDirty)
            saveImportSettingsStore();

        // Begin batch imports
        startBatchImport(importTasks);

        // Refresh project panel if anything changed
        if (anyChanges && panelProject != nullptr)
            panelProject->triggerRefresh();
    }

    // Reset so that it will check again
    showingMessageBox = false;
}

void Manager::refreshWindowTitle()
{
    if (!projectOpened)
    {
        window->setWindowTitle(initialWindowTitle);
    }
    else
    {
        if (worldName == "")
            window->setWindowTitle(initialWindowTitle + " - " + projectName + " - Untitled");
        else
            window->setWindowTitle(initialWindowTitle + " - " + projectName + " - " + worldName + ".world");

        // While the game panel is running, scene edits are temporary (reverted
        // on Stop) and must not mark the window title dirty.
        if (!projectSaved && !(panelGame && panelGame->getPlayState() != GamePlayState::Stopped))
            window->setWindowTitle(window->getWindowTitle() + "*");
    }
}

void Manager::closeEditor()
{
    if (!projectSaved)
    {
        showingMessageBox = true;

        auto result = pfd::message(
                          "Unsaved Changes",
                          "Project not saved. Do you really want to quit?",
                          pfd::choice::yes_no,
                          pfd::icon::warning)
                          .result();

        if (result == pfd::button::yes)
        {
            window->setRunning(false); // user confirmed quit
        }
    }
    else
    {
        window->setRunning(false);
    }
}

void Manager::clearWorld(bool forced)
{
    if (!forced)
    {
        if (projectOpened && worldName != "" && !projectSaved)
        {
            showingMessageBox = true;

            auto result = pfd::message(
                              "Unsaved Changes",
                              "World not saved. Do you really want to close this world?",
                              pfd::choice::yes_no,
                              pfd::icon::warning)
                              .result();

            if (result == pfd::button::no)
            {
                return;
            }
        }
    }

    if (!world)
        return;

    // A background lighting bake holds raw pointers to the scene objects that
    // are about to be destroyed; stop it before tearing the world down.
    cancelLightingBakeAndWait();

    // If the game is running, Stop it first: the Play snapshot, the physics
    // bodies and the script/animator runtimes all reference scene objects that
    // are about to be deleted, and the eventual pressStop() would restore into
    // freed memory.
    if (panelGame && panelGame->getPlayState() != GamePlayState::Stopped)
        panelGame->pressStop();

    // Runtime animators keep a raw pointer to the mesh they drive — tear them
    // down before that mesh is deleted or the per-frame stepAnimators() call
    // will dereference freed nodes.
    stopAnimators();

    // Baked nav meshes are keyed by object UUIDs that are about to disappear.
    clearAllNavMeshes();

    // Tear the terrain down BEFORE the scene graph. kTerrain owns the kMesh it
    // adds to the scene, and kTerrain::unload() removes that mesh from the
    // (still-live) scene and deletes it. Destroying the mesh through
    // deleteObjectRecursive() first would double-free it, and unloading after
    // the scene was deleted would dereference a dangling kScene — that was the
    // remaining crash on New World for worlds that contain terrain. The manager
    // itself is destroyed so the next terrain is initialised against the new
    // scene instead of the freed one.
    if (terrainManager)
    {
        terrainManager->clear();
        delete terrainManager;
        terrainManager = nullptr;
    }

    // Unregister every non-editor camera BEFORE deleting scene objects so the
    // world's camera list never holds pointers to freed cameras.
    {
        auto cams = world->getCameras();
        for (kCamera *c : cams)
            if (c != editorCamera)
                world->removeCamera(c);
    }

    // Destroy the game scenes but keep the editor scene at index 0: it owns
    // editor-only scenery (the grid mesh, ...) that main.cpp and the World
    // panel keep raw pointers to, and kWorld::serialize(1) writes world files
    // from index 1 onwards. Note that getScenes() returns a COPY of the scene
    // list, so each scene must be unregistered with removeScene() — calling
    // clear() on the returned vector was a no-op that left the world pointing
    // at freed kScene objects. That dangling scene list was the crash when
    // picking New World while a world was already open.
    std::vector<kScene *> scenes = world->getScenes();
    for (size_t i = 1; i < scenes.size(); ++i)
    {
        kScene *scene = scenes[i];
        if (!scene)
            continue;
        if (scene->getRootNode())
        {
            for (kObject *child : scene->getRootNode()->getChildren())
            {
                deleteObjectRecursive(child);
            }
            scene->getRootNode()->getChildren().clear();
            delete scene->getRootNode();
        }
        world->removeScene(scene);
        delete scene;
    }

    // The manager's scene pointer and every selection referenced objects that
    // have just been freed.
    scene = nullptr;
    selectedObject = nullptr;
    selectedScene = nullptr;
    selectedObjects.clear();
    defaultGameCamera = nullptr;

    // Drop stale Ingame UI (.ui) and particle asset object links (their objects
    // are gone).
    clearObjectUiAssets();
    clearObjectParticleAssets();
}

bool Manager::newWorld()
{
    // Ask user if they want to save unsaved changes
    if (!projectSaved)
    {
        showingMessageBox = true;
        auto result = pfd::message(
                          "Unsaved Changes",
                          "The current world has unsaved changes. Do you want to create a new world without saving?",
                          pfd::choice::yes_no,
                          pfd::icon::warning)
                          .result();
        showingMessageBox = false;
        if (result == pfd::button::no)
            return false;
    }

    clearWorld(true); // force clear, skip second prompt
    resetToFreshWorld();

    // Notify the renderer that the scene graph has been rebuilt.
    if (renderer)
        renderer->setOctreeDirty();

    return true;
}

void Manager::resetToFreshWorld()
{
    if (!world)
        return;

    // A running game holds a snapshot of the very scene we are replacing.
    if (panelGame && panelGame->getPlayState() != GamePlayState::Stopped)
        panelGame->pressStop();

    // Any animator runtime / nav mesh keyed to the old objects is stale.
    stopAnimators();
    clearAllNavMeshes();

    // Terrain tiles own the meshes they registered in the old scene: let the
    // manager unload them while that scene is still alive, then drop it so the
    // next terrain is initialised against the fresh scene. (Same reasoning as
    // in clearWorld().)
    if (terrainManager)
    {
        terrainManager->clear();
        delete terrainManager;
        terrainManager = nullptr;
    }

    // The editor scene lives at index 0 (main.cpp creates it before the game
    // scene and kWorld::serialize(1) skips it when saving). It must survive a
    // reset: main.cpp and the World panel keep raw pointers to it and to the
    // grid mesh it owns, so deleting it left dangling pointers in the render
    // loop. Only recreate it in the degenerate case where it is missing.
    std::vector<kScene *> scenes = world->getScenes();
    if (scenes.empty())
        world->createScene("_EditorScene_");

    // Remove non-editor cameras from the world before deleting game scene
    // objects — otherwise the world's camera list would hold dangling pointers.
    {
        auto cams = world->getCameras();
        for (kCamera *c : cams)
            if (c != editorCamera)
                world->removeCamera(c);
    }

    // Remove any leftover game scenes (everything from index 1 on). getScenes()
    // returns a copy, so iterate the snapshot and unregister each scene.
    for (size_t i = 1; i < scenes.size(); ++i)
    {
        kScene *s = scenes[i];
        if (!s)
            continue;
        if (s->getRootNode())
        {
            for (kObject *child : s->getRootNode()->getChildren())
                deleteObjectRecursive(child);
            s->getRootNode()->getChildren().clear();
            delete s->getRootNode();
        }
        world->removeScene(s);
        delete s;
    }

    // Create a fresh default game scene
    kScene *freshScene = world->createScene("Scene");
    freshScene->setActive(true);
    applyDefaultSkybox(freshScene);
    loadDefaultWorldInto(freshScene);
    setScene(freshScene);

    // Put the editor viewport camera back to the default framing it starts the
    // session with, so a new world does not open looking wherever the previous
    // world's camera happened to be left. The orbit pivot/distance are staged
    // through editorCamLoadPending — the same channel loadWorld() uses to
    // restore a saved pose — so main.cpp adopts them and the first orbit drag
    // does not snap the camera.
    if (editorCamera)
    {
        const kVec3 defaultPivot(0.0f, 3.5f, 0.0f);
        const kVec3 defaultPos(-7.0f, 4.0f, 12.0f);

        editorCamera->setCameraType(kCameraType::CAMERA_TYPE_FREE);
        editorCamera->setPosition(defaultPos);
        editorCamera->setLookAt(defaultPivot);
        editorCamera->setFOV(60.0f);

        editorCamOrbitPivot = defaultPivot;
        editorCamOrbitDistance = glm::length(defaultPos - defaultPivot);
        editorCamLoadPending = true;
    }

    // Reset editor state
    selectedObject = nullptr;
    selectedScene = nullptr;
    worldSelected = false;
    selectedObjects.clear();
    defaultGameCamera = nullptr;
    worldName = "";
    worldPath.clear();
    projectSaved = false;
    undoRedo.clear();

    refreshWindowTitle();

    if (panelHierarchy)
        panelHierarchy->refreshList();

    std::cout << "New world created." << std::endl;
}

void Manager::clearActiveSceneObjects()
{
    kScene *s = getCreationScene();
    if (!s || !s->getRootNode())
        return;

    // A running game drives the very objects that are about to be deleted.
    if (panelGame && panelGame->getPlayState() != GamePlayState::Stopped)
        panelGame->pressStop();

    stopAnimators();
    clearAllNavMeshes();

    // Terrain tiles own the mesh they registered in the scene; release the
    // terrain manager before the scene objects go away (same reasoning as
    // clearWorld()).
    if (terrainManager)
    {
        terrainManager->clear();
        delete terrainManager;
        terrainManager = nullptr;
    }

    const std::vector<kObject *> kids = s->getRootNode()->getChildren();
    for (kObject *child : kids)
    {
        if (!child)
            continue;
        switch (child->getType())
        {
            case NODE_TYPE_LIGHT:
                s->removeLight(static_cast<kLight *>(child));
                break;
            case NODE_TYPE_MESH:
                s->removeMesh(static_cast<kMesh *>(child));
                break;
            default:
                // Cameras are unregistered from the world by deleteObjectRecursive.
                s->removeObject(child);
                break;
        }
        deleteObjectRecursive(child);
    }
    s->getRootNode()->getChildren().clear();

    selectedObject = nullptr;
    selectedScene = nullptr;
    selectedObjects.clear();
    defaultGameCamera = nullptr;
    clearObjectUiAssets();
    clearObjectParticleAssets();
    undoRedo.clear();

    if (renderer)
        renderer->setOctreeDirty();
    if (panelHierarchy)
        panelHierarchy->refreshList();

    projectSaved = false;
    refreshWindowTitle();
}

bool Manager::mergeWorldFile(const kString &path)
{
    if (!world)
        return false;

    // Resolve the path: absolute first, then relative to the project folder so
    // script-authored paths like "Assets/Worlds/Town.world" just work.
    std::error_code ec;
    fs::path srcPath(path);
    if (!fs::exists(srcPath, ec) || !fs::is_regular_file(srcPath, ec))
        srcPath = projectPath / path;
    if (!fs::exists(srcPath, ec) || !fs::is_regular_file(srcPath, ec))
    {
        std::cerr << "mergeWorldFile: file not found: " << path << "\n";
        return false;
    }

    if (panelGame && panelGame->getPlayState() != GamePlayState::Stopped)
        panelGame->pressStop();

    // Load through the standalone loader into a throw-away world, then adopt
    // its scenes and cameras.
    kWorld *temp = new kWorld();
    temp->setAssetManager(world->getAssetManager());
    const bool loaded = temp->loadFromFile(srcPath.string());
    if (!loaded)
    {
        delete temp;
        return false;
    }

    std::vector<kScene *> merged = temp->getScenes();
    if (merged.empty())
    {
        delete temp;
        return false;
    }

    for (kScene *scene : merged)
    {
        if (!scene)
            continue;
        scene->setAssetManager(world->getAssetManager());
        world->addScene(scene, scene->getUuid());
    }
    for (kCamera *cam : temp->getCameras())
        if (cam)
            world->addCamera(cam, cam->getUuid());
    // temp owns neither the scenes nor the cameras (its destructor only frees
    // its own script manager), so deleting it leaves the adopted nodes intact.
    delete temp;

    // Make sure the adopted objects' script assets are known to the open
    // world's script manager (the temporary world registered them on its own).
    kScriptManager *sm = world->getScriptManager();
    if (sm)
    {
        std::function<void(kObject *)> registerScripts = [&](kObject *o)
        {
            if (!o)
                return;
            for (kScript &comp : o->getScripts())
            {
                const kString sid = comp.scriptUuid.empty() ? comp.uuid : comp.scriptUuid;
                if (sid.empty() || sm->getScriptAsset(sid))
                    continue;
                if (!comp.fileName.empty())
                    sm->registerScriptAsset(sid, comp.fileName);
            }
            for (kObject *c : o->getChildren())
                registerScripts(c);
        };
        for (kScene *scene : merged)
            if (scene && scene->getRootNode())
                registerScripts(scene->getRootNode());
    }

    // Show the merged content in the editor.
    if (merged.front())
        setScene(merged.front());
    selectedObject = nullptr;
    selectedScene = nullptr;
    selectedObjects.clear();
    defaultGameCamera = nullptr;

    if (renderer)
        renderer->setOctreeDirty();
    if (panelHierarchy)
        panelHierarchy->refreshList();

    projectSaved = false;
    refreshWindowTitle();
    return true;
}

void Manager::deleteObjectRecursive(kObject *node)
{
    if (!node)
        return;

    // Delete all children first
    for (kObject *child : node->getChildren())
    {
        deleteObjectRecursive(child);
    }

    // Clear the children list to avoid dangling pointers
    node->getChildren().clear();

    // If this node is a camera, remove it from the world camera list
    // before deletion so that PanelGame::findGameCamera() won't return
    // a dangling pointer and crash (e.g. when applying a prefab).
    if (node->getType() == NODE_TYPE_CAMERA)
    {
        kCamera *cam = static_cast<kCamera *>(node);
        if (world)
            world->removeCamera(cam);
        if (defaultGameCamera == cam)
            defaultGameCamera = nullptr;
    }

    // Finally delete this node
    delete node;
}

kString Manager::checkAssetType(const fs::path &p)
{
    auto ext = p.extension().string();

    if (ext == ".txt" || ext == ".ini" || ext == ".xml" || ext == ".json")
        return "text";
    else if (ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".png" || ext == ".gif" || ext == ".tga")
        return "image";
    else if (ext == ".as")
        return "script";
    else if (ext == ".mp3" || ext == ".wav" || ext == ".ogg")
        return "audio";
    else if (ext == ".mp4" || ext == ".mov" || ext == ".avi" || ext == ".webm")
        return "video";
    else if (ext == ".obj" || ext == ".fbx" || ext == ".gltf" || ext == ".glb" || ext == ".dae" || ext == ".stl")
        return "mesh";
    else if (ext == ".prefab" || ext == ".pfb")
        return "prefab";
    else if (ext == ".particle")
        return "particle";
    else if (ext == ".world")
        return "world";
    else if (ext == ".mat")
        return "material";
    else if (ext == ".glsl" || ext == ".hlsl")
        return "shader"; // hand-written raw shader (with `// @var` annotations)
    else if (ext == ".animator")
        return "animator";
    else if (ext == ".animation")
        return "animation";
    else if (ext == ".cinematic")
        return "cinematic"; // dedicated type: the cinematic pickers filter on it
    else if (ext == ".ui")
        return "ui";
    else if (ext == ".inst")
        return "meshInstance"; // lightweight reference to a source mesh (hardware instancing)
    else if (ext == ".nii" ||
             (ext == ".gz" && p.filename().string().size() > 7 &&
              p.filename().string().compare(p.filename().string().size() - 7, 7, ".nii.gz") == 0))
        return "volume"; // NIfTI MRI / scientific volume -> 3D texture (sampler3D)

    return "unknown"; // Unknown
}

void Manager::startBatchImport(const std::vector<ImportTask> &tasks)
{
    if (tasks.empty())
        return;

    {
        std::scoped_lock lock(queueMutex);
        importQueue = tasks;
    }

    filesProcessed = 0;
    batchDone = false;
    showImportPopup = true;

    importFuture = std::async(std::launch::async, [this]()
                              {
		for (auto& task : importQueue)
		{
			if (task.type == "mesh")
			{
				// The import settings (scale / tangents / animation) ride along on
				// the task, so a re-import on another machine honours what the user
				// chose instead of silently falling back to defaults. The fallback
				// re-reads the Library metadata and then the git-tracked store,
				// which also covers tasks queued before that snapshot existed.
				json settings = task.settings;
				if (!settings.is_object() || settings.empty())
					settings = assetSettingsFor(task.uuid, task.inputPath);

				MeshImportOptions opt;
				opt.scaleFactor = settings.value("scaleFactor", 1.0f);
				opt.tangents = settings.value("tangents", 0);
				opt.importAnimation = settings.value("importAnimation", true);
				opt.generateLightmapUV = settings.value("generateLightmapUV", false);

				std::string err;
				task.success = convertMeshToGlbEx(task.inputPath, task.outputPath, opt, &err, &task.warnings);
				if (!task.success)
					task.errorMsg = err.empty() ? "mesh import failed" : err;
			}
			else if (task.type == "image")
			{
				// Honour the per-texture import settings (snapshotted on the task,
				// otherwise resolved from the Library metadata and then from the
				// git-tracked store) so a batch re-import — source change, importer
				// version bump or a fresh clone — never resets the user's choices.
				// Missing keys fall back to the ImageImportOptions defaults.
				json settings = task.settings;
				if (!settings.is_object() || settings.empty())
					settings = assetSettingsFor(task.uuid, task.inputPath);
				ImageImportOptions imgOpt = imageImportOptionsFromJson(settings, ImageImportOptions{});
				task.success = convertImageToDDS(task.inputPath, task.outputPath, imgOpt);
				if (!task.success)
					task.errorMsg = "image import failed (unsupported or corrupt source file?)";
			}
			else if (task.type == "audio")
			{
				// Honour the per-clip audio import settings (crop, fades,
				// volume, normalize, pitch) exactly like mesh/image imports.
				// The snapshot on the task is preferred; older tasks fall back
				// to the Library metadata and then the git-tracked store.
				json settings = task.settings;
				if (!settings.is_object() || settings.empty())
					settings = assetSettingsFor(task.uuid, task.inputPath);
				AudioImportOptions audOpt = audioImportOptionsFromJson(settings);
				task.success = convertAudioToWav(task.inputPath, task.outputPath, audOpt);
				if (!task.success)
					task.errorMsg = "audio import failed (unsupported or corrupt source file?)";
			}
			else
			{
				// Not handled yet -> mark as skipped
				task.success = false;
				task.errorMsg = "asset type '" + task.type + "' not supported yet";
				std::cout << "Skipping: " << task.inputPath << " (type=" << task.type << " not supported yet)\n";
			}

			filesProcessed++;
		}
		batchDone = true; });
}

void Manager::drawImportPopup(PanelConsole *console)
{
    if (showImportPopup)
    {
        kGuiManager *gui = console->gui;
        kVec2 center = gui->getMainViewportCenter();
        gui->setNextWindowPos(center, ImGuiCond_Appearing, kVec2(0.5f, 0.5f));

        if (gui->popupModal("Importing Assets...", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            int totalFiles = (int)importQueue.size();
            int processed = filesProcessed.load();

            float progress = (totalFiles > 0) ? (float)processed / (float)totalFiles : 0.0f;

            if (!batchDone)
            {
                gui->text("Converting files...");
                gui->progressBar(progress, kVec2(250.f, 0.f));
                gui->text("Processed " + std::to_string(processed) + " / " + std::to_string(totalFiles));
                gui->popupEnd();
            }
            else
            {
                if (importEndTime.time_since_epoch().count() == 0)
                    importEndTime = std::chrono::steady_clock::now();

                gui->text("Import complete!");

                gui->progressBar(progress, kVec2(250.f, 0.f));
                gui->text("Processed " + std::to_string(processed) + " / " + std::to_string(totalFiles));

                for (auto &task : importQueue)
                {
                    // Non-fatal importer warnings (orange), logged once per task
                    // regardless of success/failure.
                    if (!task.warningsLogged)
                    {
                        for (const std::string &w : task.warnings)
                            console->addLog(LogLevel::Warning, "[Import] %s: %s",
                                            task.inputPath.generic_string().c_str(), w.c_str());
                        task.warningsLogged = true;
                    }

                    if (!task.success && !task.reported)
                    {
                        // Audio files play directly from source — WAV conversion is
                        // a best-effort optimisation, not a hard requirement.
                        LogLevel lvl = (task.type == "audio") ? LogLevel::Warning : LogLevel::Error;
                        console->addLog(lvl, "[Import] Failed to convert '%s': %s",
                                        task.inputPath.generic_string().c_str(),
                                        task.errorMsg.empty() ? "unknown error" : task.errorMsg.c_str());
                        task.reported = true;

                        // Remember the failure for this source content so the next
                        // scan doesn't queue the very same doomed import again (see
                        // checkAssetChange).
                        if (!task.uuid.empty())
                        {
                            auto fit = fileMap.find(task.uuid);
                            if (fit != fileMap.end())
                                failedImports[task.uuid] = fit->second.checksum;
                        }
                    }
                    else if (task.success && !task.reported && task.type == "mesh" && !task.thumbnailPath.empty())
                    {
                        thumbnailQueue.push_back({task.uuid, task.outputPath, task.thumbnailPath, "mesh"});
                        task.reported = true;
                    }
                    else if (task.success && !task.reported && task.type == "image" && !task.thumbnailPath.empty())
                    {
                        thumbnailQueue.push_back({task.uuid, task.inputPath, task.thumbnailPath, "image"});
                        // The converted texture is now on disk. Drop cached GPU
                        // textures and bump the reload counter so UI panels that
                        // cache raw texture ids (e.g. Ingame UI) refresh their view.
                        if (!task.uuid.empty())
                        {
                            textureCache.erase(task.uuid);
                            textureCache.erase(task.uuid + "#linear");
                        }
                        ++textureReloadGeneration;
                        task.reported = true;
                    }

                    // A re-imported asset that the open world/scene references is
                    // pushed back into the live scene here, once its conversion has
                    // actually finished. This is the earliest point the new
                    // Library/ImportedAssets file is guaranteed ready, since the
                    // conversion ran on a worker thread. Entries are erased so the
                    // refresh happens exactly once (this loop re-runs each frame
                    // while the completion popup is shown).
                    if (!task.uuid.empty())
                    {
                        auto pit = reimportReloadPending.find(task.uuid);
                        if (pit != reimportReloadPending.end())
                        {
                            if (task.success)
                                applyAssetReload(task.uuid);
                            reimportReloadPending.erase(pit);
                            task.reloadHandled = true;
                        }
                    }

                    // A newly imported asset that the currently open world/scene
                    // already references — most commonly a mesh whose converted
                    // .glb did not exist when the world was loaded, leaving a
                    // placeholder object behind — is pushed back into the live
                    // scene here, once its conversion has actually finished. The
                    // completion loop re-runs every frame while this popup is
                    // shown, so reloadHandled keeps the relatedness scan and the
                    // refresh to a single attempt per task.
                    if (task.success && !task.reloadHandled && !task.uuid.empty())
                    {
                        task.reloadHandled = true;
                        if (isAssetReferencedByOpenScene(task.uuid))
                            applyAssetReload(task.uuid);
                    }
                }

                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - importEndTime).count() >= 2)
                {
                    gui->closeCurrentPopup();
                    showImportPopup = false;
                    importEndTime = {};

                    // Safety net: if a second re-import started (and overwrote
                    // importQueue) before this batch finished, a parked UUID may
                    // never have appeared in the loop above. Flush whatever is
                    // left, but only where the converted file now exists — a
                    // still-running or failed conversion must not trigger a reload
                    // against a file that is not there.
                    if (!reimportReloadPending.empty())
                    {
                        fs::path importedDir = projectPath / "Library" / "ImportedAssets";
                        for (auto it = reimportReloadPending.begin();
                             it != reimportReloadPending.end();)
                        {
                            const kString &ruuid = *it;
                            bool ready = false;
                            for (const char *ext : {".glb", ".dds", ".wav"})
                            {
                                if (fs::exists(importedDir / (ruuid + ext)))
                                {
                                    ready = true;
                                    break;
                                }
                            }
                            // Types without a Library conversion (material, shader,
                            // prefab, ...) park nothing, so a missing file means the
                            // conversion is not ready yet — keep waiting.
                            if (ready)
                            {
                                applyAssetReload(ruuid);
                                it = reimportReloadPending.erase(it);
                            }
                            else
                            {
                                auto fit = fileMap.find(ruuid);
                                if (fit != fileMap.end() && fit->second.type != "mesh" &&
                                    fit->second.type != "image" && fit->second.type != "audio")
                                {
                                    applyAssetReload(ruuid);
                                    it = reimportReloadPending.erase(it);
                                }
                                else
                                {
                                    ++it;
                                }
                            }
                        }
                    }
                }

                gui->popupEnd();

                importTasks.clear();
            }
        }
    }
}

void Manager::processThumbnailQueue(PanelConsole *console)
{
    if (thumbnailQueue.empty())
        return;

    ThumbnailTask task = thumbnailQueue.front();
    thumbnailQueue.erase(thumbnailQueue.begin());

    // Skip if thumbnail already exists
    if (fs::exists(task.thumbnailPath))
        return;

    // Skip stale tasks whose source no longer exists (e.g. the asset was moved or
    // deleted after the task was queued). checkAssetChange re-queues with the
    // correct path when a thumbnail is actually missing, so dropping these is safe
    // — and avoids spurious "cannot open" errors in the console.
    if (!task.srcPath.empty() && !fs::exists(task.srcPath))
        return;

    if (task.type == "audio")
    {
        const int THUMB = 128;
        const uint8_t BG = 42;
        const uint8_t WAVE_COLOR_R = 80;
        const uint8_t WAVE_COLOR_G = 160;
        const uint8_t WAVE_COLOR_B = 220;

        std::vector<uint8_t> canvas(THUMB * THUMB * 4);
        for (int i = 0; i < THUMB * THUMB * 4; i += 4)
        {
            canvas[i] = BG;
            canvas[i + 1] = BG;
            canvas[i + 2] = BG;
            canvas[i + 3] = 255;
        }

        const int centerY = THUMB / 2;
        const int maxAmplitude = THUMB / 2 - 6;

        // Attempt to decode the actual audio file for a real waveform.
        // Use the same custom backends (libvorbis, libopus) as convertAudioToWav
        // and the audio preview engine so .ogg (Vorbis) and .opus files decode.
        float* pcmData = nullptr;
        ma_uint64 frameCount = 0;
        {
            ma_decoder_config decCfg = ma_decoder_config_init(ma_format_f32, 1, 0);

            ma_decoding_backend_vtable* customBackends[] = {
                ma_decoding_backend_libvorbis,
                ma_decoding_backend_libopus,
            };
            decCfg.ppCustomBackendVTables = customBackends;
            decCfg.customBackendCount     = sizeof(customBackends) / sizeof(customBackends[0]);
            decCfg.pCustomBackendUserData = nullptr;

            ma_result mr = ma_decode_file(task.srcPath.string().c_str(), &decCfg,
                                          &frameCount, (void**)&pcmData);
            if (mr != MA_SUCCESS)
            {
                pcmData = nullptr;
                frameCount = 0;
            }
        }

        std::vector<float> monoBuf;
        if (pcmData && frameCount > 0)
        {
            // Cap at ~60 seconds at 48 kHz to limit memory usage.
            const ma_uint64 capFrames = 48000 * 60;
            if (frameCount > capFrames)
                frameCount = capFrames;

            monoBuf.assign(pcmData, pcmData + (size_t)frameCount);
            ma_free(pcmData, NULL);
        }

        if (!monoBuf.empty())
        {
            // Draw one vertical bar per pixel column, derived from the actual samples.
            const int numBars = THUMB;
            size_t samplesPerBar = monoBuf.size() / (size_t)numBars;
            if (samplesPerBar < 1)
                samplesPerBar = 1;

            for (int bar = 0; bar < numBars; ++bar)
            {
                size_t start = (size_t)bar * samplesPerBar;
                size_t end = start + samplesPerBar;
                if (end > monoBuf.size())
                    end = monoBuf.size();

                // Peak amplitude within this slice.
                float peak = 0.0f;
                for (size_t s = start; s < end; ++s)
                {
                    float a = std::abs(monoBuf[s]);
                    if (a > peak) peak = a;
                }

                int barH = (int)(peak * (float)maxAmplitude);
                if (barH < 1) barH = 1;
                if (barH > maxAmplitude) barH = maxAmplitude;

                // Draw the vertical bar — brighter near centre, fading toward edges.
                for (int dy = -barH; dy <= barH; ++dy)
                {
                    int py = centerY + dy;
                    if (py < 0 || py >= THUMB)
                        continue;
                    int idx = (py * THUMB + bar) * 4;

                    float fade = 1.0f - (std::abs((float)dy) / (float)barH) * 0.45f;
                    canvas[idx]     = (uint8_t)((float)WAVE_COLOR_R * fade);
                    canvas[idx + 1] = (uint8_t)((float)WAVE_COLOR_G * fade);
                    canvas[idx + 2] = (uint8_t)((float)WAVE_COLOR_B * fade);
                    canvas[idx + 3] = 255;
                }
            }
        }
        else
        {
            // Fallback: a simple centred horizontal line when decoding fails.
            int idx = centerY * THUMB * 4;
            for (int x = 4; x < THUMB - 4; ++x)
            {
                int i = idx + x * 4;
                canvas[i]     = WAVE_COLOR_R;
                canvas[i + 1] = WAVE_COLOR_G;
                canvas[i + 2] = WAVE_COLOR_B;
                canvas[i + 3] = 180;
            }
        }

        stbi_write_png(task.thumbnailPath.string().c_str(), THUMB, THUMB, 4, canvas.data(), THUMB * 4);
        if (panelProject != nullptr)
            panelProject->triggerRefresh();
        return;
    }

    if (task.type == "image")
    {
        // Load source image, fit into 128x128 canvas, save as PNG
        const int THUMB = 128;
        const uint8_t BG = 42;

        int w, h, c;
        unsigned char *src = stbi_load(task.srcPath.string().c_str(), &w, &h, &c, 4);
        if (!src)
        {
            console->addLog(LogLevel::Error,
                            ("[Error] Thumbnail: failed to load image " + task.srcPath.generic_string()).c_str());
            return;
        }

        float scale = std::min((float)THUMB / w, (float)THUMB / h);
        int fitW = std::max(1, (int)(w * scale));
        int fitH = std::max(1, (int)(h * scale));

        std::vector<uint8_t> resized(fitW * fitH * 4);
        stbir_resize_uint8_linear(src, w, h, 0, resized.data(), fitW, fitH, 0, STBIR_RGBA);
        stbi_image_free(src);

        // Fill canvas with background, then blit the resized image centered
        std::vector<uint8_t> canvas(THUMB * THUMB * 4);
        for (int i = 0; i < THUMB * THUMB * 4; i += 4)
        {
            canvas[i] = BG;
            canvas[i + 1] = BG;
            canvas[i + 2] = BG;
            canvas[i + 3] = 255;
        }
        int offX = (THUMB - fitW) / 2;
        int offY = (THUMB - fitH) / 2;
        for (int y = 0; y < fitH; y++)
            for (int x = 0; x < fitW; x++)
            {
                int s = (y * fitW + x) * 4;
                int d = ((offY + y) * THUMB + (offX + x)) * 4;
                canvas[d] = resized[s];
                canvas[d + 1] = resized[s + 1];
                canvas[d + 2] = resized[s + 2];
                canvas[d + 3] = resized[s + 3];
            }

        bool saved = stbi_write_png(task.thumbnailPath.string().c_str(),
                                    THUMB, THUMB, 4, canvas.data(), THUMB * 4) != 0;
        if (!saved)
            console->addLog(LogLevel::Error,
                            ("[Error] Thumbnail: failed to save " + task.thumbnailPath.generic_string()).c_str());
        else if (panelProject != nullptr)
            panelProject->triggerRefresh();

        return;
    }

    // Material thumbnail — render a sphere with the material's shader
    if (task.type == "material")
    {
        static const char *kPinkVS = R"(
			#version 330 core
			layout(location = 0) in vec3 aPosition;
			uniform mat4 modelMatrix;
			uniform mat4 viewMatrix;
			uniform mat4 projectionMatrix;
			void main() {
				gl_Position = projectionMatrix * viewMatrix * modelMatrix * vec4(aPosition, 1.0);
			}
		)";
        static const char *kPinkFS = R"(
			#version 330 core
			out vec4 fragColor;
			void main() { fragColor = vec4(1.0, 0.0, 1.0, 1.0); }
		)";

        nlohmann::json matJson;
        {
            std::ifstream f(task.srcPath);
            if (!f.is_open())
            {
                console->addLog(LogLevel::Error,
                                ("[Error] Material thumbnail: cannot open " + task.srcPath.generic_string()).c_str());
                return;
            }
            try
            {
                f >> matJson;
            }
            catch (...)
            {
                console->addLog(LogLevel::Error,
                                ("[Error] Material thumbnail: invalid JSON in " + task.srcPath.generic_string()).c_str());
                return;
            }
        }

        kMesh *sphere = kMeshGenerator::generateSphere(1.0f, 32, 32);
        if (!sphere)
            return;
        sphere->calculateModelMatrix();

        // Build the material exactly like the inspector preview / scene does, so
        // the thumbnail reflects the @var parameters. Falls back to a pink error
        // shader if the material's shader can't be built.
        kMaterial *mat = buildMaterialFromJson(matJson);
        if (!mat)
        {
            static kShader *s_shaderPink = nullptr;
            if (!s_shaderPink)
            {
                s_shaderPink = new kShader();
                s_shaderPink->loadShadersCode(kPinkVS, kPinkFS);
            }
            mat = new kMaterial();
            mat->setShader(s_shaderPink);
        }

        sphere->setMaterial(mat);

        bool saved = false;
        try
        {
            thumbnailRenderer.setBackgroundColor(kVec4(42 / 255.0f, 42 / 255.0f, 42 / 255.0f, 1.0f));
            thumbnailRenderer.renderMeshWithMaterial(sphere);
            saved = thumbnailRenderer.saveToFile(task.thumbnailPath.generic_string());
        }
        catch (...)
        {
            saved = false;
        }

        // Neither kMesh nor kMaterial take ownership, delete each separately
        // shader is cached static — not deleted here
        delete sphere;
        delete mat;

        if (!saved)
            console->addLog(LogLevel::Error,
                            ("[Error] Material thumbnail: failed to save " + task.thumbnailPath.generic_string()).c_str());
        else if (panelProject != nullptr)
            panelProject->triggerRefresh();
        return;
    }

    // Mesh thumbnail — rendered via offscreen renderer
    kAssetManager *am = getAssetManager();
    if (!am)
        return;
    kMesh *mesh = am->loadMesh(task.srcPath.generic_string());
    if (!mesh)
    {
        console->addLog(LogLevel::Error,
                        ("[Error] Thumbnail: failed to load mesh " + task.srcPath.generic_string()).c_str());
        return;
    }

    mesh->calculateModelMatrix();

    bool saved = false;
    try
    {
        thumbnailRenderer.setBackgroundColor(kVec4(42 / 255.0f, 42 / 255.0f, 42 / 255.0f, 1.0f));
        thumbnailRenderer.renderMesh(mesh);
        saved = thumbnailRenderer.saveToFile(task.thumbnailPath.generic_string());
    }
    catch (...)
    {
        saved = false;
    }

    if (!saved)
        console->addLog(LogLevel::Error,
                        ("[Error] Thumbnail: failed to save " + task.thumbnailPath.generic_string()).c_str());
    else if (panelProject != nullptr)
        panelProject->triggerRefresh();
    // Mesh is owned by the asset manager — do not delete manually.
}

void Manager::selectObject(const kString uuid, bool clearList)
{
    selectedScene = nullptr;
    worldSelected = false;

    if (clearList)
        selectedObjects.clear();

    auto it = std::find(selectedObjects.begin(), selectedObjects.end(), uuid);
    if (it == selectedObjects.end())
    {
        selectedObjects.push_back(uuid);
    }
}

void Manager::deselectObject(const kString uuid)
{
    auto it = std::find(selectedObjects.begin(), selectedObjects.end(), uuid);
    if (it != selectedObjects.end())
    {
        selectedObjects.erase(it);
    }
}

kObject *Manager::findObjectByUuid(const kString &uuid)
{
    // Fast path: objectMap (populated by hierarchy panel)
    auto it = objectMap.find(uuid);
    if (it != objectMap.end() && it->second.object)
        return it->second.object;

    // Search helper: recursively find a kObject by UUID in a scene graph.
    auto findInScene = [](kScene *s, const kString &uuid) -> kObject *
    {
        if (!s || !s->getRootNode())
            return nullptr;
        std::function<kObject *(kObject *)> find = [&](kObject *node) -> kObject *
        {
            for (kObject *child : node->getChildren())
            {
                if (child->getUuid() == uuid)
                    return child;
                if (kObject *hit = find(child))
                    return hit;
            }
            return nullptr;
        };
        return find(s->getRootNode());
    };

    // Fallback: traverse the scene graph of the active editing context first —
    // the prefab world while the Prefab panel drives the Hierarchy, the game
    // world otherwise — then the other one so cross-context lookups (e.g. an
    // object referenced while World is focused during prefab editing) still
    // resolve.
    if (hierarchyShowsPrefab)
    {
        if (kObject *found = findInScene(prefabScene, uuid))
            return found;
        return findInScene(scene, uuid);
    }

    if (kObject *found = findInScene(scene, uuid))
        return found;

    // Objects in the prefab world are separate from the game world's graph.
    if (prefabEditing && prefabScene)
        return findInScene(prefabScene, uuid);

    return nullptr;
}

std::vector<TransformState> Manager::captureSelectedTransforms()
{
    std::vector<TransformState> states;
    const auto &sel = getActiveSelectedObjects();
    for (const auto &uuid : sel)
    {
        kObject *obj = findObjectByUuid(uuid);
        if (!obj)
            continue;
        states.push_back({uuid, obj->getPosition(), obj->getRotation(), obj->getScale()});
    }
    return states;
}

// ---------------------------------------------------------------------------
// Ingame UI (.ui) object registry
//
// The engine's kObject has no generic metadata slot, so the mapping from a
// scene object to the .ui asset it displays lives here (not on the object).
// It is round-tripped through the world file as an extra "ui" key per object.
// ---------------------------------------------------------------------------
static std::unordered_map<kString, kString> g_objectUiAssets; // object uuid -> .ui asset uuid
static std::unordered_map<kString, Manager::UiObjectSettings> g_objectUiSettings; // 3D GUI options
static std::unordered_map<kString, kString> g_objectParticleAssets; // object uuid -> .particle asset uuid

// Injects the "ui" key into every serialized object node that has a registered
// .ui reference, so the link survives save/load, duplication and undo snapshots.
//
// NOTE: the walk must visit *every* nested value, not just a node's "children"
// array — a serialized world stores objects under scenes[].objects[], which is
// an ordinary keyed array, so descending only through "children" would miss them
// and the .ui link would be lost on save/reload.
static void injectUiRefsIntoJson(nlohmann::json &node)
{
    if (node.is_array())
    {
        for (auto &child : node)
            injectUiRefsIntoJson(child);
        return;
    }
    if (!node.is_object())
        return;

    if (node.contains("uuid") && node["uuid"].is_string())
    {
        kString uuid = node["uuid"].get<std::string>();
        auto it = g_objectUiAssets.find(uuid);
        if (it != g_objectUiAssets.end() && !it->second.empty())
        {
            node["ui"] = it->second;
            Manager::UiObjectSettings s;
            auto sit = g_objectUiSettings.find(uuid);
            if (sit != g_objectUiSettings.end())
                s = sit->second;
            node["ui_world"] = s.worldSpace;
            node["ui_interactive"] = s.interactive;
            node["ui_pixels_per_unit"] = s.pixelsPerUnit;
            node["ui_canvas_background"] = s.canvasBackground;
        }

        // Particle objects: persist the .particle asset link so the Inspector's
        // "Edit Particle" button survives save/load.
        auto pit = g_objectParticleAssets.find(uuid);
        if (pit != g_objectParticleAssets.end() && !pit->second.empty())
            node["particle_asset"] = pit->second;
    }

    for (auto it = node.begin(); it != node.end(); ++it)
        injectUiRefsIntoJson(it.value());
}

// Forward decls — defined further down in this file but needed by
// duplicateSelectedObjects below.
static kObject *loadObjectFromJson(const nlohmann::json &obj, kScene *scene, kWorld *world,
                                   kAssetManager *am, const fs::path &projectPath,
                                   kCamera *editorCamera, kObject *parent = nullptr,
                                   kTerrainManager *terrainMgr = nullptr);
static void pushInstantiateCommand(Manager *mgr, kObject *root);
static void reapplyMaterialsRecursive(Manager *mgr, kObject *node, const fs::path &projectPath);
static void assignImportChildUuidsRec(kObject *root);

// Walk a serialized kObject JSON tree and replace every UUID with a fresh one
// so the cloned subtree doesn't collide with its original. Recurses into the
// "children" array and also bumps the per-component UUIDs that kObject emits
// (scripts, particles, audio sources / listeners) so attachments stay unique.
static void regenerateUuidsRecursive(nlohmann::json &j)
{
    if (!j.is_object())
        return;

    if (j.contains("uuid") && j["uuid"].is_string())
        j["uuid"] = generateUuid();

    for (const char *key : {"script", "scripts", "particles",
                            "audio_sources", "audio_listeners"})
    {
        if (j.contains(key) && j[key].is_array())
            for (auto &item : j[key])
                if (item.is_object() && item.contains("uuid") && item["uuid"].is_string())
                    item["uuid"] = generateUuid();
    }

    if (j.contains("children") && j["children"].is_array())
        for (auto &c : j["children"])
            regenerateUuidsRecursive(c);
}

void Manager::dirtySceneOctrees()
{
    if (renderer) renderer->setOctreeDirty();
    if (gameRenderer) gameRenderer->setOctreeDirty();
    if (particleRenderer) particleRenderer->setOctreeDirty();
    if (prefabRenderer) prefabRenderer->setOctreeDirty();
}

void Manager::duplicateSelectedObjects()
{
    kScene *s = getCreationScene();
    if (!s || selectedObjects.empty())
        return;

    kAssetManager *am = getAssetManager();
    kWorld *w = getCreationWorld();

    // Snapshot the current selection — loadObjectFromJson + pushInstantiateCommand
    // will rewrite selectedObjects below, so we can't iterate the live vector.
    std::vector<kString> sourceUuids = selectedObjects;
    std::vector<kObject *> duplicates;
    duplicates.reserve(sourceUuids.size());

    for (const auto &uuid : sourceUuids)
    {
        kObject *src = findObjectByUuid(uuid);
        if (!src)
            continue;

        // The .particle link is keyed by the object's UUID, which is regenerated
        // below; capture it from the source so the duplicate inherits the link.
        const kString srcParticleAsset = getObjectParticleAsset(src->getUuid());

        nlohmann::json j = src->serialize();
        regenerateUuidsRecursive(j);
        injectUiRefsIntoJson(j); // carry the .ui link onto the duplicate

        kObject *clone = loadObjectFromJson(j, s, w, am,
                                            projectPath, editorCamera, nullptr);
        if (clone)
        {
            if (!srcParticleAsset.empty())
            {
                setObjectParticleAsset(clone->getUuid(), srcParticleAsset);
                refreshObjectParticlesFromAsset(clone->getUuid());
            }

            // Rebuild the runtime material from the cloned material UUID so the
            // duplicate looks identical immediately (not only after a reload).
            reapplyMaterialsRecursive(this, clone, projectPath);

            // A procedural primitive is rebuilt from its marker, which creates
            // a fresh default material. If that failed (e.g. the shader could
            // not be created), the mesh would have no drawable material and
            // silently vanish; fall back to the source object's working
            // material in that case.
            kMesh *dstMesh = dynamic_cast<kMesh *>(clone);
            kMesh *srcMesh = dynamic_cast<kMesh *>(src);
            if (dstMesh != nullptr && srcMesh != nullptr &&
                srcMesh->getMaterial() != nullptr)
            {
                kMaterial *dm = dstMesh->getMaterial();
                if (dm == nullptr || dm->getShader() == nullptr ||
                    dm->getShader()->getShaderProgram() == 0)
                {
                    dstMesh->setMaterial(srcMesh->getMaterial(), /*setChildren*/ false);
                }
            }
            duplicates.push_back(clone);
        }
    }

    if (duplicates.empty())
        return;

    // Make the new objects the active selection.
    selectedObjects.clear();
    for (kObject *obj : duplicates)
        selectedObjects.push_back(obj->getUuid());
    selectedObject = duplicates.back();

    if (panelHierarchy)
        panelHierarchy->refreshList();

    // New geometry may be static, so invalidate every renderer's cached octree
    // (world + game panels). Without this the duplicate is absent from the
    // visibility set and gets frustum-culled until the octree rebuilds.
    dirtySceneOctrees();

    projectSaved = false;
    refreshWindowTitle();

    // One undo step per spawned root — mirrors how individual createMesh /
    // createLight / etc. push their own InstantiateCommand. Ctrl+Z undoes the
    // duplicates one at a time, in reverse spawn order.
    for (kObject *obj : duplicates)
        pushInstantiateCommand(this, obj);
}

void Manager::deleteSelectedObjects()
{
    kScene *s = getCreationScene();
    if (!s || selectedObjects.empty())
        return;

    std::vector<DeletedObjectInfo> deleted;

    // Terrain tiles are owned by the terrain manager, not by the scene graph.
    // Removing just their mesh left the kTerrain alive with a detached mesh, and
    // the next rebuild (adding a neighbour, sculpting, ensureTilesLoaded) put that
    // mesh straight back — the "deleted tiles reappear" bug. Delete the tile
    // itself instead.
    std::vector<std::pair<int, int>> terrainTilesToRemove;
    for (const auto &uuid : selectedObjects)
    {
        kMesh *m = dynamic_cast<kMesh *>(findObjectByUuid(uuid));
        if (m == nullptr || m->getSerializeType() != "terrain")
            continue;
        if (terrainManager == nullptr || panelTerrain == nullptr)
            continue;
        for (const auto &pair : terrainManager->getTiles())
        {
            kTerrain *tile = pair.second.get();
            if (tile != nullptr && tile->getMesh() == m)
            {
                terrainTilesToRemove.emplace_back(tile->getGridX(), tile->getGridZ());
                break;
            }
        }
    }

    for (const auto &coord : terrainTilesToRemove)
    {
        if (panelTerrain != nullptr)
            panelTerrain->removeTerrainTile(coord.first, coord.second);
    }

    // Drop the removed tiles from the processed list: they are gone from the
    // terrain manager, so the generic mesh removal below would touch a dangling
    // mesh and the DeleteCommand would try to restore it.
    std::vector<kString> remaining;
    remaining.reserve(selectedObjects.size());
    for (const auto &uuid : selectedObjects)
    {
        kObject *obj = findObjectByUuid(uuid);
        if (obj == nullptr)
            continue;
        if (!terrainTilesToRemove.empty())
        {
            kMesh *m = dynamic_cast<kMesh *>(obj);
            if (m != nullptr && m->getSerializeType() == "terrain")
                continue;
        }
        remaining.push_back(uuid);
    }

    for (const auto &uuid : remaining)
    {
        kObject *obj = findObjectByUuid(uuid);
        if (!obj)
            continue;

        kNodeType type = obj->getType();

        if (type == NODE_TYPE_LIGHT)
            s->removeLight(static_cast<kLight *>(obj));
        else
            s->removeMesh(static_cast<kMesh *>(obj));

        deleted.push_back({obj, type, s});
    }

    if (deleted.empty())
    {
        // Only terrain tiles were selected (they are already removed).
        selectedObjects.clear();
        selectedObject = nullptr;
        if (panelHierarchy)
            panelHierarchy->refreshList();
        dirtySceneOctrees();
        return;
    }

    auto cmd = std::make_unique<DeleteCommand>(
        this, std::move(deleted), selectedObjects, selectedObject);

    selectedObjects.clear();
    selectedObject = nullptr;

    if (panelHierarchy)
        panelHierarchy->refreshList();
    dirtySceneOctrees();

    undoRedo.push(std::move(cmd));
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Recursively collect all UUIDs reachable under node (excluding the node itself).
static void collectUuids(kObject *node, std::vector<kString> &out, kObject **firstObj)
{
    for (kObject *child : node->getChildren())
    {
        out.push_back(child->getUuid());
        if (*firstObj == nullptr)
            *firstObj = child;
        collectUuids(child, out, firstObj);
    }
}

// Apply a Phong material to a mesh.
static void applyDefaultMaterial(kMesh *mesh, kAssetManager *am)
{
    kShader *shader = am->loadGlslFromResource("SHADER_MESH_PHONG");
    kMaterial *mat = am->createMaterial(shader);
    mat->setAmbientColor(kVec3(1.0f, 1.0f, 1.0f));
    mat->setDiffuseColor(kVec3(0.5f, 0.5f, 0.5f));
    mesh->setMaterial(mat);
}

// Apply a gizmo icon material to a light.
static void applyLightIcon(kLight *light, kAssetManager *am, const char *gizmoResource)
{
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND); // blend so the icon's drop shadow / soft edges show
    kTexture2D *tex = am->loadTexture2DFromResource(gizmoResource, "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    light->setMaterial(mat);
}

// Apply the GIZMO_CAMERA icon material to a camera so it renders as a
// billboard in the editor view (skipped automatically by the renderer when
// the camera being drawn is also the active view camera).
static void applyCameraIcon(kCamera *cam, kAssetManager *am)
{
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND); // blend so the icon's drop shadow / soft edges show
    kTexture2D *tex = am->loadTexture2DFromResource("GIZMO_CAMERA", "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    cam->setMaterial(mat);
}

// Apply the GIZMO_AUDIO icon material to an audio-source object.
static void applyAudioIcon(kObject *obj, kAssetManager *am)
{
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);
    kTexture2D *tex = am->loadTexture2DFromResource("GIZMO_AUDIO", "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    obj->setMaterial(mat);
}

// Apply the GIZMO_LISTENER icon material to an audio-listener object.
static void applyAudioListenerIcon(kObject *obj, kAssetManager *am)
{
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);
    kTexture2D *tex = am->loadTexture2DFromResource("GIZMO_LISTENER", "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    obj->setMaterial(mat);
}

// Apply the GIZMO_DECAL icon material to a decal as its editor gizmo billboard.
// The decal's projection material carries the decal artwork, so the icon uses a
// separate slot on kDecal instead of overwriting it.
static void applyDecalIcon(kDecal *decal, kAssetManager *am)
{
    if (!decal || !am)
        return;
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);
    kTexture2D *tex = am->loadTexture2DFromResource("GIZMO_DECAL", "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    decal->setIconMaterial(mat);
}

// Apply the generic empty-object image gizmo material (an editor billboard icon
// drawn by the renderer at the gizmo's offset position).
static void applyEmptyGizmoIcon(kObject *obj, kAssetManager *am)
{
    if (!obj || !am)
        return;
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);
    kTexture2D *tex = am->loadTexture2DFromResource("GIZMO_EMPTY", "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    obj->setMaterial(mat);
}

void Manager::setObjectGizmoShape(kObject *obj, kGizmoShape shape)
{
    if (!obj)
        return;

    const kGizmoShape prev = obj->getGizmoShape();
    obj->setGizmoShape(shape);

    if (shape == kGizmoShape::GIZMO_SHAPE_IMAGE)
    {
        // The image gizmo is realized as a billboard icon material.
        if (prev != kGizmoShape::GIZMO_SHAPE_IMAGE)
        {
            if (kAssetManager *am = getAssetManager())
                applyEmptyGizmoIcon(obj, am);
        }
    }
    else if (prev == kGizmoShape::GIZMO_SHAPE_IMAGE)
    {
        // Leaving the image gizmo: drop the icon material. Empty objects carry
        // no other material, so this never removes real user artwork.
        obj->setMaterial(nullptr, false);
    }

    projectSaved = false;
    refreshWindowTitle();
}

// ---------------------------------------------------------------------------
// Edit — selection helpers
// ---------------------------------------------------------------------------

void Manager::selectAll()
{
    if (!scene)
        return;

    std::vector<kString> newSel;
    kObject *newSelObj = nullptr;
    collectUuids(scene->getRootNode(), newSel, &newSelObj);

    if (newSel == selectedObjects)
        return;

    auto before = selectedObjects;
    auto beforeObj = selectedObject;

    selectedObjects = newSel;
    selectedObject = newSelObj;

    undoRedo.push(std::make_unique<SelectCommand>(this, before, beforeObj, newSel, newSelObj));
}

void Manager::deselectAll()
{
    if (selectedObjects.empty())
        return;

    auto before = selectedObjects;
    auto beforeObj = selectedObject;

    selectedObjects.clear();
    selectedObject = nullptr;

    undoRedo.push(std::make_unique<SelectCommand>(this, before, beforeObj, std::vector<kString>{}, nullptr));
}

void Manager::invertSelection()
{
    if (!scene)
        return;

    std::set<kString> currentSet(selectedObjects.begin(), selectedObjects.end());

    std::vector<kString> allUuids;
    kObject *dummy = nullptr;
    collectUuids(scene->getRootNode(), allUuids, &dummy);

    std::vector<kString> newSel;
    kObject *newSelObj = nullptr;
    for (const auto &uuid : allUuids)
    {
        if (currentSet.find(uuid) == currentSet.end())
        {
            newSel.push_back(uuid);
            if (newSelObj == nullptr)
                newSelObj = findObjectByUuid(uuid);
        }
    }

    auto before = selectedObjects;
    auto beforeObj = selectedObject;

    selectedObjects = newSel;
    selectedObject = newSelObj;

    undoRedo.push(std::make_unique<SelectCommand>(this, before, beforeObj, newSel, newSelObj));
}

// ---------------------------------------------------------------------------
// Object creation — shared post-creation logic
// ---------------------------------------------------------------------------

static void finishCreate(Manager *mgr, kObject *obj, kScene *scene,
                         std::function<void()> undoFn, std::function<void()> redoFn)
{
    // Place the new object at the editor camera's look-at point so it appears
    // where the user is looking. After an F-focus this is the framed object's
    // position; in prefab editing it is the prefab preview orbit pivot.
    obj->setPositionForced(mgr->getCreationPosition());
    // Creation may add a static mesh (or geometry a static parent owns), so
    // every renderer's octree must be rebuilt on the next frame.
    mgr->dirtySceneOctrees();

    kString uuid = obj->getUuid();
    mgr->selectedObject = obj;
    mgr->selectObject(uuid, true);

    if (mgr->panelHierarchy)
        mgr->panelHierarchy->refreshList();

    mgr->undoRedo.push(std::make_unique<PropertyCommand>(
        std::move(undoFn), std::move(redoFn)));
}

kVec3 Manager::getCreationPosition() const
{
    // The editor camera's live orbit pivot is its look-at point; F-focus sets it
    // to the framed object's centre. The prefab editor uses its own pivot.
    if (hierarchyShowsPrefab)
        return prefabOrbitPivot;
    return editorCamOrbitPivot;
}

// ---------------------------------------------------------------------------
// Create Scene
// ---------------------------------------------------------------------------

void Manager::createSceneObject()
{
    kWorld *w = getCreationWorld();
    kScene *newScene = w->createScene("New Scene");

    undoRedo.push(std::make_unique<PropertyCommand>(
        [this, w, newScene]()
        { w->removeScene(newScene); },
        [this, w, newScene]()
        { w->addScene(newScene); }));
}

// ---------------------------------------------------------------------------
// Create Empty
// ---------------------------------------------------------------------------

void Manager::createEmpty()
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    kObject *obj = new kObject();
    obj->setName("Empty");
    s->addObject(obj);
    kString uuid = obj->getUuid();

    finishCreate(this, obj, s, [this, s, obj, uuid]()
                 {
            s->removeObject(obj);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == obj) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, obj, uuid]()
                 {
            s->addObject(obj, uuid);
            selectedObject = obj;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

// ---------------------------------------------------------------------------
// Primitive auto-physics — when a procedural primitive (cube / sphere /
// capsule / cylinder / plane) is created we attach a physics descriptor whose
// shape and size match the generated mesh, so the object already behaves as a
// rigid body / collider when the scene is played, without the user having to
// add a physics component manually.
// ---------------------------------------------------------------------------
static void configurePrimitivePhysics(kMesh *mesh)
{
    const kString type = mesh->getPrimitiveType();
    if (type.empty())
        return;

    // Compute the object-space bounds from the generated vertices so the
    // collider always matches the actual geometry (works for any generator
    // size argument, not just the defaults).
    const std::vector<kVec3> &verts = mesh->getVerticesRef();
    if (verts.empty())
        return;

    float minX = verts[0].x, minY = verts[0].y, minZ = verts[0].z;
    float maxX = verts[0].x, maxY = verts[0].y, maxZ = verts[0].z;
    for (const kVec3 &v : verts)
    {
        minX = std::min(minX, v.x);
        minY = std::min(minY, v.y);
        minZ = std::min(minZ, v.z);
        maxX = std::max(maxX, v.x);
        maxY = std::max(maxY, v.y);
        maxZ = std::max(maxZ, v.z);
    }
    const float extX = std::max(0.0f, (maxX - minX) * 0.5f);
    const float extY = std::max(0.0f, (maxY - minY) * 0.5f);
    const float extZ = std::max(0.0f, (maxZ - minZ) * 0.5f);
    const float radius = std::max(extX, extZ);

    kPhysicsObjectDesc &desc = mesh->getPhysicsDesc();
    // Solid primitives spawn dynamic so they fall and collide at play time.
    desc.type = kPhysicsObjectType::Dynamic;
    desc.mass = 1.0f;

    if (type == "cube")
    {
        desc.shape.type        = kPhysicsShapeType::Box;
        desc.shape.halfExtents = kVec3(extX, extY, extZ);
    }
    else if (type == "sphere")
    {
        desc.shape.type   = kPhysicsShapeType::Sphere;
        desc.shape.radius = radius;
    }
    else if (type == "cylinder")
    {
        desc.shape.type   = kPhysicsShapeType::Cylinder;
        desc.shape.radius = radius;
        desc.shape.height = extY * 2.0f; // total height
    }
    else if (type == "capsule")
    {
        desc.shape.type = kPhysicsShapeType::Capsule;
        desc.shape.radius = radius;
        // Descriptor height is the cylindrical-segment length: the mesh's
        // total tip-to-tip height (2*extY) minus its two hemispherical caps
        // (2*radius), matching how kPhysicsObject builds the Jolt capsule.
        desc.shape.height = std::max(0.001f, extY * 2.0f - 2.0f * radius);
    }
    else if (type == "plane")
    {
        desc.shape.type        = kPhysicsShapeType::Plane;
        desc.type              = kPhysicsObjectType::Static; // Jolt planes are static-only
        desc.shape.halfExtents = kVec3(extX, extY, extZ);    // x/z drive the broadphase rect
    }
    else
    {
        return; // Unknown marker — leave the object without a physics body.
    }

    mesh->setHasPhysicsDesc(true);
}

// ---------------------------------------------------------------------------
// Create Mesh Primitive
// ---------------------------------------------------------------------------

void Manager::createMeshPrimitive(kMesh *mesh, const kString &name)
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    kAssetManager *am = getAssetManager();
    if (am)
        applyDefaultMaterial(mesh, am);

    mesh->setName(name);

    // New primitives get a matching physics body automatically (shape + size).
    configurePrimitivePhysics(mesh);

    s->addMesh(mesh);
    kString uuid = mesh->getUuid();

    finishCreate(this, mesh, s, [this, s, mesh, uuid]()
                 {
            s->removeMesh(mesh);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == mesh) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, mesh, uuid]()
                 {
            s->addMesh(mesh, uuid);
            selectedObject = mesh;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

// ---------------------------------------------------------------------------
// Create Mesh from file
// ---------------------------------------------------------------------------

void Manager::createMeshFromFile()
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    auto result = pfd::open_file("Open Mesh", "",
                                 {"Mesh files", "*.obj *.fbx *.gltf *.glb",
                                  "All files", "*"})
                      .result();

    if (result.empty())
        return;

    kString filePath = result[0];
    kAssetManager *am = getAssetManager();
    if (!am)
        return;

    kMesh *mesh = am->loadMesh(filePath);
    if (!mesh)
        return;

    mesh->setLoaded(true);
    mesh->setFileName(filePath);

    // Derive a display name from the filename
    fs::path p(filePath);
    mesh->setName(p.stem().string());

    if (am)
        applyDefaultMaterial(mesh, am);
    assignImportChildUuidsRec(mesh);

    scene->addMesh(mesh);
    kString uuid = mesh->getUuid();

    finishCreate(this, mesh, scene, [this, mesh, uuid]()
                 {
            scene->removeMesh(mesh);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == mesh) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, mesh, uuid]()
                 {
            scene->addMesh(mesh, uuid);
            selectedObject = mesh;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

// ---------------------------------------------------------------------------
// Create Light
// ---------------------------------------------------------------------------

void Manager::createLight(kLightType type)
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    kAssetManager *am = getAssetManager();

    kLight *light = nullptr;
    const char *gizmoRes = "GIZMO_SUN_LIGHT";

    if (type == LIGHT_TYPE_SUN)
    {
        light = s->addSunLight(kVec3(0, 3, 0), kVec3(0, -1, 0),
                               kVec3(1.0f, 1.0f, 1.0f),
                               kVec3(1.0f, 1.0f, 1.0f));
        light->setName("Sun Light");
        gizmoRes = "GIZMO_SUN_LIGHT";
    }
    else if (type == LIGHT_TYPE_POINT)
    {
        light = s->addPointLight(kVec3(0, 2, 0),
                                 kVec3(1.0f, 1.0f, 1.0f),
                                 kVec3(1.0f, 1.0f, 1.0f));
        light->setName("Point Light");
        gizmoRes = "GIZMO_POINT_LIGHT";
    }
    else if (type == LIGHT_TYPE_SPOT)
    {
        light = s->addSpotLight(kVec3(0, 3, 0),
                                kVec3(1.0f, 1.0f, 1.0f),
                                kVec3(1.0f, 1.0f, 1.0f));
        light->setName("Spot Light");
        gizmoRes = "GIZMO_SPOT_LIGHT";
    }
    else
        return;

    light->setPower(1.0f);
    if (am)
        applyLightIcon(light, am, gizmoRes);

    kString uuid = light->getUuid();

    finishCreate(this, light, s, [this, s, light, uuid]()
                 {
            s->removeLight(light);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == light) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, light, uuid]()
                 {
            s->addLight(light);
            selectedObject = light;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

// ---------------------------------------------------------------------------
// Create Camera
// ---------------------------------------------------------------------------

void Manager::createCamera()
{
    kScene *s = getCreationScene();
    kWorld *w = getCreationWorld();
    if (!s)
        return;

    kCamera *cam = new kCamera();
    cam->setName("Camera");
    cam->setPosition(kVec3(0.0f, 1.0f, 5.0f));
    cam->setLookAt(kVec3(0.0f, 0.0f, 0.0f));
    cam->setFOV(60.0f);

    s->addObject(cam);
    w->addCamera(cam, cam->getUuid()); // also register in world camera list
    if (kAssetManager *am = getAssetManager())
        applyCameraIcon(cam, am);
    kString uuid = cam->getUuid();

    finishCreate(this, cam, s, [this, s, w, cam, uuid]()
                 {
            s->removeObject(cam);
            w->removeCamera(cam);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == cam) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, w, cam, uuid]()
                 {
            s->addObject(cam, uuid);
            w->addCamera(cam, uuid);
            selectedObject = cam;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

void Manager::createTerrain()
{
    if (!scene)
        return;

    // A scene may only hold a single terrain — if one already exists, select it
    // instead of creating another.
    {
        kObject *existing = nullptr;
        if (scene->getRootNode())
        {
            std::function<void(kObject *)> scan = [&](kObject *n)
            {
                if (existing || !n)
                    return;
                kMesh *m = dynamic_cast<kMesh *>(n);
                if (m && m->getSerializeType() == "terrain")
                {
                    existing = m;
                    return;
                }
                for (kObject *c : n->getChildren())
                {
                    if (existing)
                        break;
                    scan(c);
                }
            };
            for (kObject *c : scene->getRootNode()->getChildren())
            {
                if (existing)
                    break;
                scan(c);
            }
        }
        if (existing)
        {
            selectedObject = existing;
            selectObject(existing->getUuid(), true);
            return;
        }
    }

    // Lazily initialise the terrain manager
    if (!terrainManager)
    {
        terrainManager = new kTerrainManager();
        terrainManager->init(scene, getAssetManager(), 256.0f, 513);
    }

    // Terrain assets are owned by the tiles and live under Library/Terrains.
    {
        fs::path libDir = projectPath / "Library" / "Terrains";
        fs::create_directories(libDir);
        terrainManager->setAssetDirectory(libDir.string());
    }

    kTerrain *tile = terrainManager->createTile(0, 0);
    if (tile)
    {
        tile->fillHeight(0.0f);
        tile->reload(true); // force mesh creation so it appears immediately

        // The tile only has its mesh (and therefore its UUID-derived file names)
        // now, so write its owned height / splat / layers / material out.
        tile->createOwnedAssets(terrainManager->getAssetDirectory());

        kMesh *mesh = tile->getMesh();
        if (mesh)
        {
            selectedObject = mesh;
            selectObject(mesh->getUuid(), true);
        }

        if (renderer)
            renderer->setOctreeDirty();
        if (panelHierarchy)
            panelHierarchy->refreshList();

        projectSaved = false;
        refreshWindowTitle();
    }
}

void Manager::createNavMesh()
{
    if (!scene)
        return;

    // A navigation surface is a plain object carrying a nav-mesh component; the
    // object's transform also positions the optional area box.
    kObject *obj = new kObject();
    obj->setName("Nav Mesh");
    obj->setHasNavMeshDesc(true);
    scene->addObject(obj);
    kString uuid = obj->getUuid();

    finishCreate(this, obj, scene, [this, obj, uuid]()
                 {
            clearNavMesh(obj);
            scene->removeObject(obj);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == obj) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, obj, uuid]()
                 {
            scene->addObject(obj, uuid);
            selectedObject = obj;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

void Manager::createAudio()
{
    if (!scene)
        return;

    kObject *obj = new kObject();
    obj->setType(kNodeType::NODE_TYPE_AUDIO);
    obj->setName("Audio Source");
    scene->addObject(obj);
    kString uuid = obj->getUuid();

    // Attach a default audio source descriptor
    kAudioSource src;
    src.uuid = generateUuid();
    src.name = "Audio Source";
    src.isActive = true;
    src.playOnAwake = false;
    src.loop = false;
    src.volume = 1.0f;
    src.pitch = 1.0f;
    src.spatialize = true;
    obj->addAudioSource(src);

    // Assign the gizmo material for audio icon billboard
    if (kAssetManager *am = getAssetManager())
        applyAudioIcon(obj, am);

    finishCreate(this, obj, scene, [this, obj, uuid]()
                 {
            scene->removeObject(obj);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == obj) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, obj, uuid]()
                 {
            scene->addObject(obj, uuid);
            selectedObject = obj;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

void Manager::createAudioListener()
{
    if (!scene)
        return;

    kObject *obj = new kObject();
    obj->setType(kNodeType::NODE_TYPE_AUDIO);
    obj->setName("Audio Listener");
    scene->addObject(obj);
    kString uuid = obj->getUuid();

    // Attach a default audio listener descriptor
    kAudioListener listener;
    listener.uuid     = generateUuid();
    listener.isActive = true;
    obj->addAudioListener(listener);

    // Assign the gizmo material for listener icon billboard
    if (kAssetManager *am = getAssetManager())
        applyAudioListenerIcon(obj, am);

    finishCreate(this, obj, scene, [this, obj, uuid]()
                 {
            scene->removeObject(obj);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == obj) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, obj, uuid]()
                 {
            scene->addObject(obj, uuid);
            selectedObject = obj;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

// Writes a default .particle document (one emitter) into @p dir and registers
// it with the project. Returns the new file path ("" on failure).
static fs::path writeDefaultParticleAsset(Manager *mgr, const fs::path &dir, const kString &baseName)
{
    if (dir.empty())
        return {};

    fs::path filePath = dir / (baseName + ".particle");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".particle");

    ParticleDoc doc;
    doc.uuid = generateUuid();
    doc.name = filePath.stem().string();
    doc.duration = 5.0f;
    doc.looping = true;
    ParticleEmitterDef emitter;
    emitter.uuid = generateUuid();
    emitter.name = "Emitter 1";
    emitter.startTime = 0.0f;
    emitter.endTime = doc.duration;
    doc.emitters.push_back(emitter);

    std::ofstream f(filePath);
    if (!f.is_open())
        return {};
    f << doc.toJson().dump(4);
    f.close();

    if (mgr)
        mgr->checkAssetChange();
    return filePath;
}

void Manager::createParticle()
{
    if (!scene)
        return;

    // Particle objects are driven by a .particle asset that is edited in the
    // Particle Editor. Create one (single default emitter) in the current
    // project folder and link the scene object to it; the Inspector then only
    // offers "Edit Particle".
    kString assetUuid;
    fs::path particleFile;
    if (projectOpened)
    {
        particleFile = writeDefaultParticleAsset(this, getCurrentDirPath(), "Particle System");
        if (!particleFile.empty())
            assetUuid = findAssetUuidByFilePath(particleFile.string());
    }

    kObject *obj = new kObject();
    obj->setName(particleFile.empty() ? kString("Particle System")
                                      : particleFile.stem().string());
    scene->addObject(obj);
    kString uuid = obj->getUuid();

    if (!assetUuid.empty())
    {
        setObjectParticleAsset(uuid, assetUuid);
        refreshObjectParticlesFromAsset(uuid);
    }
    else
    {
        // No project / file could not be written: keep a plain default emitter
        // so the object still exists in the scene.
        kParticle p;
        p.uuid = generateUuid();
        p.name = "Particle System";
        p.isActive = true;
        p.looping = true;
        obj->addParticle(p);
    }
    if (obj->getParticles().empty())
    {
        kParticle p;
        p.uuid = generateUuid();
        p.name = obj->getName();
        obj->addParticle(p);
    }

    finishCreate(this, obj, scene, [this, obj, uuid]()
                 {
            scene->removeObject(obj);
            setObjectParticleAsset(uuid, "");
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == obj) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, obj, uuid, assetUuid]()
                 {
            scene->addObject(obj, uuid);
            if (!assetUuid.empty())
            {
                setObjectParticleAsset(uuid, assetUuid);
                refreshObjectParticlesFromAsset(uuid);
            }
            selectedObject = obj;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

// ---------------------------------------------------------------------------
// Decal helpers
// ---------------------------------------------------------------------------

// Build a fresh material for a decal from one of the built-in shaders.
//   "flat"  -> Unlit (not affected by scene lighting)  [SHADER_MESH_FLAT]
//   "pbr"   -> Physically-based (lit)                  [SHADER_MESH_PBR]
//   "phong" -> Phong (lit)                             [SHADER_MESH_PHONG]
static void applyDecalShaderMaterial(kDecal *decal, kAssetManager *am,
                                     const kString &type)
{
    if (!decal || !am)
        return;

    const char *res = "SHADER_MESH_FLAT";
    if (type == "pbr")
        res = "SHADER_MESH_PBR";
    else if (type == "phong")
        res = "SHADER_MESH_PHONG";

    kShader *shader = am->loadGlslFromResource(res);
    if (!shader)
        return;

    kMaterial *mat = am->createMaterial(shader);
    mat->setAmbientColor(kVec3(1.0f, 1.0f, 1.0f));
    mat->setDiffuseColor(kVec3(1.0f, 1.0f, 1.0f));
    mat->setSpecularColor(kVec3(1.0f, 1.0f, 1.0f));
    mat->setShininess(32.0f);
    mat->setMetallic(0.0f);
    mat->setRoughness(0.6f);
    // Stickers are alpha-blended so RGBA artwork composites over the surface.
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);

    decal->setMaterial(mat);
    decal->setMaterialUuid("");
    decal->setShaderType(type);
}

bool Manager::applyDecalShaderType(kDecal *decal, const kString &type)
{
    if (!decal)
        return false;
    if (type != "flat" && type != "pbr" && type != "phong")
        return false;
    applyDecalShaderMaterial(decal, getAssetManager(), type);
    projectSaved = false;
    refreshWindowTitle();
    return true;
}

void Manager::rebuildDecal(kDecal *decal)
{
    if (!decal)
        return;
    // The projected geometry is rebuilt in the renderer on the next frame.
    decal->markGeometryDirty();
}

// ---------------------------------------------------------------------------
// Create Decal
// ---------------------------------------------------------------------------

void Manager::createDecal()
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    kDecal *decal = new kDecal();
    decal->setName("Decal");
    s->addObject(decal);
    kString uuid = decal->getUuid();

    // Give the decal a flat, unlit, alpha-blended default material so it shows
    // as a plain white sticker immediately. The user can later switch the shader
    // type (flat/pbr/phong) or assign a .mat whose albedo map carries the decal
    // artwork. A separate icon material drives the editor gizmo billboard.
    if (kAssetManager *am = getAssetManager())
    {
        applyDecalShaderMaterial(decal, am, decal->getShaderType());
        applyDecalIcon(decal, am);
    }

    finishCreate(this, decal, s, [this, s, decal, uuid]()
                 {
            s->removeObject(decal);
            selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                                  selectedObjects.end());
            if (selectedObject == decal) selectedObject = nullptr;
            if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, decal, uuid]()
                 {
            s->addObject(decal, uuid);
            selectedObject = decal;
            selectObject(uuid, true);
            if (panelHierarchy) panelHierarchy->refreshList(); });
}

fs::path Manager::resolveAudioFileByUuid(const kString &audioUuid)
{
    if (audioUuid.empty() || projectPath.empty())
        return {};

    static const char *kAudioExts[] = {".wav", ".ogg", ".mp3", ".flac"};

    // 1) Converted copy under Library/ImportedAssets.
    for (const char *ext : kAudioExts)
    {
        fs::path cand = projectPath / "Library" / "ImportedAssets" / (audioUuid + ext);
        if (fs::exists(cand))
            return cand;
    }

    // 2) Live registry (assets.json -> Assets/<relative path>).
    auto it = fileMap.find(audioUuid);
    if (it != fileMap.end() && it->second.type == "audio")
    {
        fs::path srcPath = projectPath / "Assets" / it->second.path;
        if (fs::exists(srcPath))
            return srcPath;
    }

    // 3) Stale-UUID recovery via Library/Metadata/<uuid>.json. When an audio
    //    asset was re-imported with a new UUID while a scene still references
    //    the old one, assets.json no longer contains the old UUID, but the old
    //    metadata file still records the original source path.
    fs::path metaPath = projectPath / "Library" / "Metadata" / (audioUuid + ".json");
    if (fs::exists(metaPath))
    {
        try
        {
            json meta;
            std::ifstream in(metaPath);
            if (in)
            {
                in >> meta;
                if (meta.is_object() && meta.value("type", std::string("")) == "audio")
                {
                    fs::path srcDir  = meta.value("src_path", std::string(""));
                    fs::path srcFile = meta.value("src_file", std::string(""));
                    if (!srcDir.empty() && !srcFile.empty())
                    {
                        fs::path srcPath = projectPath / srcDir / srcFile;
                        if (fs::exists(srcPath))
                            return srcPath;
                    }
                }
            }
        }
        catch (...)
        {
        }
    }

    return {};
}

fs::path Manager::resolveAudioAssetPath(const kString &audioUuid)
{
    return resolveAudioFileByUuid(audioUuid);
}

void Manager::startAudioPreview(kAudioSource &src)
{
    // If already previewing this same source, stop it (toggle off).
    if (audioPreviewClip && audioPreviewSourceUuid == src.uuid)
    {
        stopAudioPreview();
        return;
    }

    // If a different clip is playing, stop it first.
    if (audioPreviewClip)
        stopAudioPreview();

    // Resolve the stored audio-file UUID to an actual filesystem path.
    fs::path audioPath = resolveAudioFileByUuid(src.audioFile);

    if (audioPath.empty() || !fs::exists(audioPath))
    {
        std::cerr << "Audio preview: cannot resolve audio file for UUID " << src.audioFile << "\n";
        return;
    }

    if (!audioPreviewManager)
    {
        audioPreviewManager = createAudioManager();
        if (!audioPreviewManager || !audioPreviewManager->init())
        {
            std::cerr << "Audio preview: failed to init audio manager\n";
            audioPreviewManager = nullptr;
            return;
        }
        // Set up a default listener so non-spatialized preview sounds are audible.
        audioPreviewManager->setListenerPosition(kVec3(0.0f));
        audioPreviewManager->setListenerDirection(kVec3(0.0f, 0.0f, -1.0f), kVec3(0.0f, 1.0f, 0.0f));
    }

    kAudio *clip = audioPreviewManager->loadAudio(audioPath.string());
    if (clip)
    {
        clip->setLooping(src.loop);
        clip->setVolume(src.volume);
        clip->setPitch(src.pitch);
        clip->setSpatialization(src.spatialize);
        if (src.fadeIn > 0.0f)
            clip->fadeIn(src.fadeIn, src.volume);
        else
            clip->play();
        audioPreviewClip = clip;
        audioPreviewSourceUuid = src.uuid;
        audioPreviewAssetUuid.clear();
    }
}

void Manager::startAudioPreviewByUuid(const kString &audioUuid)
{
    // Toggle: if already previewing this asset, stop.
    if (audioPreviewClip && audioPreviewAssetUuid == audioUuid)
    {
        stopAudioPreview();
        return;
    }

    // Stop any other preview.
    if (audioPreviewClip)
        stopAudioPreview();

    // Resolve to the audio file (Library/ImportedAssets, registry, or
    // stale-UUID metadata recovery).
    fs::path libPath = resolveAudioFileByUuid(audioUuid);
    if (libPath.empty())
    {
        std::cerr << "Audio preview: cannot resolve audio file for UUID " << audioUuid
                  << " (tried Library/ImportedAssets and Assets/)" << std::endl;
        return;
    }
    std::cout << "[Audio Preview] Playing: " << libPath.string() << std::endl;

    if (!audioPreviewManager)
    {
        audioPreviewManager = createAudioManager();
        if (!audioPreviewManager || !audioPreviewManager->init())
        {
            std::cerr << "Audio preview: failed to init audio manager\n";
            audioPreviewManager = nullptr;
            return;
        }
        // Set up a default listener so non-spatialized preview sounds are audible.
        audioPreviewManager->setListenerPosition(kVec3(0.0f));
        audioPreviewManager->setListenerDirection(kVec3(0.0f, 0.0f, -1.0f), kVec3(0.0f, 1.0f, 0.0f));
    }

    kAudio *clip = audioPreviewManager->loadAudio(libPath.string());
    if (clip)
    {
        clip->setLooping(false);
        clip->setVolume(1.0f);
        clip->setPitch(1.0f);
        clip->setSpatialization(false);
        clip->play();
        audioPreviewClip = clip;
        audioPreviewAssetUuid = audioUuid;
        audioPreviewSourceUuid.clear();
    }
}

void Manager::stopAudioPreview()
{
    if (audioPreviewClip && audioPreviewManager)
    {
        audioPreviewClip->stop();
        audioPreviewManager->unloadAudio(audioPreviewClip);
    }
    audioPreviewClip = nullptr;
    audioPreviewSourceUuid.clear();
    audioPreviewAssetUuid.clear();
}

bool Manager::isAudioPreviewPlaying() const
{
    return audioPreviewClip && audioPreviewClip->isPlaying();
}

bool Manager::isAudioAssetPreviewPlaying() const
{
    return audioPreviewClip && audioPreviewClip->isPlaying() && !audioPreviewAssetUuid.empty();
}

// ---------------------------------------------------------------------------
// In-game audio (runtime playback during Game panel Play)
// ---------------------------------------------------------------------------

void Manager::startGameAudio()
{
    // Already running — stop the current clips first to avoid duplicates.
    if (!gameAudioEntries.empty())
        stopGameAudio();

    if (!world)
        return;

    // Create the audio engine once and keep it alive across Play/Stop cycles.
    // Destroying and recreating ma_engine on every stop causes a race with the
    // audio callback thread, leading to access-violation crashes inside
    // ma_engine_uninit.  The engine is destroyed only when the editor exits.
    if (!gameAudioManager)
    {
        gameAudioManager = createAudioManager();
        if (!gameAudioManager || !gameAudioManager->init())
        {
            std::cerr << "[GameAudio] Failed to initialise audio engine.\n";
            delete gameAudioManager;
            gameAudioManager = nullptr;
            return;
        }
    }

    // Route the world's particle system (and scripts) to the same audio engine
    // so particle sound effects share the game mixer instead of opening a
    // second audio device.
    world->setAudioManager(gameAudioManager);

    // Reclaim any clips that finished fading out during a previous stop.
    for (auto &retired : gameAudioRetired)
    {
        if (retired && !retired->isPlaying())
            gameAudioManager->unloadAudio(retired);
    }
    gameAudioRetired.clear();

    gameAudioHasSpatial = false;
    gameAudioEntries.clear();

    const auto &scenes = world->getScenes();

    // Walk every object in every scene and start audio sources that are
    // both active and marked play-on-awake.
    std::function<void(kObject *)> walk = [&](kObject *node)
    {
        if (!node || !node->getActive())
            return;

        for (const kAudioSource &src : node->getAudioSources())
        {
            if (!src.isActive || !src.playOnAwake || src.audioFile.empty())
                continue;

            // Resolve the audio file path (same logic as startAudioPreview).
            fs::path audioPath = resolveAudioFileByUuid(src.audioFile);

            if (audioPath.empty() || !fs::exists(audioPath))
            {
                std::cerr << "[GameAudio] Cannot resolve audio file for source '"
                          << src.name << "' (UUID " << src.audioFile << ")\n";
                continue;
            }

            kAudio *clip = gameAudioManager->loadAudio(audioPath.string());
            if (!clip)
            {
                std::cerr << "[GameAudio] Failed to load '" << audioPath.string() << "'\n";
                continue;
            }

            // Apply all source properties to the loaded clip.
            clip->setLooping(src.loop);
            clip->setVolume(src.volume);
            clip->setPitch(src.pitch);
            clip->setSpatialization(src.spatialize);
            if (src.spatialize)
            {
                clip->setAttenuationModel(src.attenuationModel);
                clip->setMinDistance(src.minDistance);
                clip->setMaxDistance(src.maxDistance);
                clip->setPosition(node->getGlobalPosition());
            }

            if (src.fadeIn > 0.0f)
                clip->fadeIn(src.fadeIn, src.volume);
            else
                clip->play();

            GameAudioEntry entry;
            entry.clip       = clip;
            entry.object     = node;
            entry.spatialize = src.spatialize;
            entry.volume     = src.volume;
            entry.pitch      = src.pitch;
            entry.loop       = src.loop;
            entry.attenuationModel = src.attenuationModel;
            entry.minDistance = src.minDistance;
            entry.maxDistance = src.maxDistance;
            entry.fadeOut    = src.fadeOut;
            entry.crossFadeTarget = src.crossFadeTarget;
            entry.crossFadeDuration = src.crossFadeDuration;
            gameAudioEntries.push_back(entry);

            if (src.spatialize)
                gameAudioHasSpatial = true;
        }

        for (kObject *child : node->getChildren())
            walk(child);
    };

    for (kScene *s : scenes)
    {
        if (s && s->getRootNode())
            walk(s->getRootNode());
    }

    // If any spatialized audio was started, immediately position the listener
    // so the first audio callback uses the correct position (before the next
    // frame's updateGameAudio call has a chance to run).
    if (gameAudioHasSpatial && gameAudioManager)
    {
        // Prefer an active kAudioListener in the scene, falling back to the
        // default game camera (if set and not the editor camera), then the
        // first non-editor camera.
        kVec3  listenerPos;
        kVec3  listenerForward;
        kVec3  listenerUp;
        bool   haveListener = false;

        // Search for an active kAudioListener first.
        {
            std::function<kObject *(kObject *)> findActiveListener = [&](kObject *node) -> kObject *
            {
                if (!node || !node->getActive())
                    return nullptr;
                for (const kAudioListener &l : node->getAudioListeners())
                    if (l.isActive)
                        return node;
                for (kObject *child : node->getChildren())
                {
                    kObject *found = findActiveListener(child);
                    if (found)
                        return found;
                }
                return nullptr;
            };

            for (kScene *s : scenes)
            {
                if (!s || !s->getRootNode())
                    continue;
                kObject *listenerObj = findActiveListener(s->getRootNode());
                if (listenerObj)
                {
                    listenerPos     = listenerObj->getGlobalPosition();
                    kQuat rot       = listenerObj->getGlobalRotation();
                    listenerForward = glm::rotate(rot, kVec3(0.0f, 0.0f, -1.0f));
                    listenerUp      = glm::rotate(rot, kVec3(0.0f, 1.0f,  0.0f));
                    haveListener    = true;
                    break;
                }
            }
        }

        // Fall back to the default game camera (if not the editor camera).
        if (!haveListener && defaultGameCamera &&
            defaultGameCamera != editorCamera)
        {
            listenerPos     = defaultGameCamera->getGlobalPosition();
            kQuat rot       = defaultGameCamera->getGlobalRotation();
            listenerForward = glm::rotate(rot, kVec3(0.0f, 0.0f, -1.0f));
            listenerUp      = glm::rotate(rot, kVec3(0.0f, 1.0f,  0.0f));
            haveListener    = true;
        }

        // Last resort: first non-editor camera in the world.
        if (!haveListener && world)
        {
            for (kCamera *cam : world->getCameras())
            {
                if (cam != editorCamera)
                {
                    listenerPos     = cam->getGlobalPosition();
                    kQuat rot       = cam->getGlobalRotation();
                    listenerForward = glm::rotate(rot, kVec3(0.0f, 0.0f, -1.0f));
                    listenerUp      = glm::rotate(rot, kVec3(0.0f, 1.0f,  0.0f));
                    haveListener    = true;
                    break;
                }
            }
        }

        if (haveListener)
        {
            gameAudioManager->setListenerPosition(listenerPos);
            gameAudioManager->setListenerDirection(listenerForward, listenerUp);
        }
    }
}

void Manager::playUiSound(const kString &audioUuid)
{
    if (audioUuid.empty())
        return;

    // UI sounds follow global volume + sound volume, never music volume.
    const float gv = globalVolume < 0.0f ? 0.0f
                   : (globalVolume > 1.0f ? 1.0f : globalVolume);
    const float sv = globalSoundVolume < 0.0f ? 0.0f
                   : (globalSoundVolume > 1.0f ? 1.0f : globalSoundVolume);
    const float volume = gv * sv;
    if (volume <= 0.0f)
        return;

    if (!uiSoundManager)
    {
        uiSoundManager = createAudioManager();
        if (!uiSoundManager || !uiSoundManager->init())
        {
            delete uiSoundManager;
            uiSoundManager = nullptr;
            return;
        }
    }

    auto it = uiSoundClips.find(audioUuid);
    kAudio *clip = (it != uiSoundClips.end()) ? it->second : nullptr;
    if (!clip)
    {
        fs::path audioPath = resolveAudioFileByUuid(audioUuid);
        if (audioPath.empty() || !fs::exists(audioPath))
            return;
        clip = uiSoundManager->loadAudio(audioPath.string());
        if (!clip)
            return;
        clip->setLooping(false);
        clip->setSpatialization(false);
        uiSoundClips[audioUuid] = clip;
    }

    // Restart from the beginning each time the state is entered.
    clip->stop();
    clip->setVolume(volume);
    clip->play();
}

void Manager::stopGameAudio()
{
    if (!gameAudioManager)
        return;

    // Stop and unload every clip that was started by startGameAudio(),
    // but keep the audio engine alive — destroying ma_engine on every
    // stop cycle races with the audio callback thread and crashes.
    //
    // A source configured with a fade-out keeps playing through its fade and
    // is parked in gameAudioRetired so updateGameAudio()/startGameAudio() can
    // unload it once miniaudio's scheduled stop has fired.
    for (auto &entry : gameAudioEntries)
    {
        if (!entry.clip)
            continue;
        if (entry.fadeOut > 0.0f && entry.clip->isPlaying())
        {
            entry.clip->fadeOut(entry.fadeOut, /*stopWhenDone*/ true);
            gameAudioRetired.push_back(entry.clip);
        }
        else
        {
            entry.clip->stop();
            gameAudioManager->unloadAudio(entry.clip);
        }
    }
    gameAudioEntries.clear();

    // Reclaim retired clips that already finished their fade-out.
    for (size_t i = 0; i < gameAudioRetired.size();)
    {
        kAudio *clip = gameAudioRetired[i];
        if (!clip || !clip->isPlaying())
        {
            if (clip)
                gameAudioManager->unloadAudio(clip);
            gameAudioRetired.erase(gameAudioRetired.begin() + (ptrdiff_t)i);
        }
        else
        {
            ++i;
        }
    }

    gameAudioHasSpatial = false;
}

void Manager::pauseGameAudio()
{
    // Pause every clip without resetting its cursor so Play can resume it later.
    for (auto &entry : gameAudioEntries)
    {
        if (entry.clip)
            entry.clip->pause();
    }
}

void Manager::resumeGameAudio()
{
    // Resume clips previously paused by pauseGameAudio(). Clips that finished
    // naturally while paused (or were never paused) are left untouched; resume()
    // is a no-op restart only for sounds that are still valid, mirroring play().
    for (auto &entry : gameAudioEntries)
    {
        if (entry.clip && entry.clip->isPaused())
            entry.clip->resume();
    }
}

void Manager::updateGameAudio(kCamera *gameCamera)
{
    if (!gameAudioManager)
        return;

    // Reclaim retired clips whose fade-out has finished.
    for (size_t i = 0; i < gameAudioRetired.size();)
    {
        kAudio *clip = gameAudioRetired[i];
        if (!clip || !clip->isPlaying())
        {
            if (clip)
                gameAudioManager->unloadAudio(clip);
            gameAudioRetired.erase(gameAudioRetired.begin() + (ptrdiff_t)i);
        }
        else
        {
            ++i;
        }
    }

    if (gameAudioEntries.empty())
        return;

    if (gameAudioHasSpatial)
    {
        kVec3 listenerPos;
        kVec3 listenerForward;
        kVec3 listenerUp;

        // Find the first active kAudioListener in the world. If one exists,
        // use its world position and orientation as the audio listener.
        // Otherwise fall back to the game camera.
        kObject *activeListener = nullptr;
        if (world)
        {
            for (kScene *s : world->getScenes())
            {
                if (!s || !s->getRootNode())
                    continue;

                std::function<kObject *(kObject *)> findListener = [&](kObject *node) -> kObject *
                {
                    if (!node || !node->getActive())
                        return nullptr;
                    for (const kAudioListener &l : node->getAudioListeners())
                        if (l.isActive)
                            return node;
                    for (kObject *child : node->getChildren())
                    {
                        kObject *found = findListener(child);
                        if (found)
                            return found;
                    }
                    return nullptr;
                };

                activeListener = findListener(s->getRootNode());
                if (activeListener)
                    break;
            }
        }

        if (activeListener)
        {
            listenerPos     = activeListener->getGlobalPosition();
            kQuat rot       = activeListener->getGlobalRotation();
            listenerForward = glm::rotate(rot, kVec3(0.0f, 0.0f, -1.0f));
            listenerUp      = glm::rotate(rot, kVec3(0.0f, 1.0f,  0.0f));
        }
        else if (gameCamera)
        {
            listenerPos     = gameCamera->getGlobalPosition();
            kQuat rot       = gameCamera->getGlobalRotation();
            listenerForward = glm::rotate(rot, kVec3(0.0f, 0.0f, -1.0f));
            listenerUp      = glm::rotate(rot, kVec3(0.0f, 1.0f,  0.0f));
        }
        else
        {
            // No listener and no camera — skip.
            return;
        }

        gameAudioManager->setListenerPosition(listenerPos);
        gameAudioManager->setListenerDirection(listenerForward, listenerUp);
    }

    // Keep each spatialized source positioned at its owning object.
    for (const auto &entry : gameAudioEntries)
    {
        if (entry.spatialize && entry.clip && entry.object)
            entry.clip->setPosition(entry.object->getGlobalPosition());
    }

    // Cross-fade a finished clip into its configured target clip.  The outgoing
    // clip is parked in gameAudioRetired (fading out, then stopped by miniaudio)
    // and reclaimed once it stops playing.
    for (auto &entry : gameAudioEntries)
    {
        if (entry.crossFaded || entry.crossFadeTarget.empty() || !entry.clip)
            continue;
        if (!entry.clip->isAtEnd())
            continue;

        entry.crossFaded = true;
        fs::path targetPath = resolveAudioFileByUuid(entry.crossFadeTarget);
        if (targetPath.empty() || !fs::exists(targetPath))
            continue;

        kAudio *oldClip = entry.clip;
        kAudio *next = gameAudioManager->crossFade(oldClip, targetPath.string(),
                                                   entry.crossFadeDuration);
        if (!next)
            continue;

        next->setLooping(entry.loop);
        next->setVolume(entry.volume);
        next->setPitch(entry.pitch);
        next->setSpatialization(entry.spatialize);
        if (entry.spatialize)
        {
            next->setAttenuationModel(entry.attenuationModel);
            next->setMinDistance(entry.minDistance);
            next->setMaxDistance(entry.maxDistance);
            if (entry.object)
                next->setPosition(entry.object->getGlobalPosition());
            gameAudioHasSpatial = true;
        }
        gameAudioRetired.push_back(oldClip);
        entry.clip = next;
    }
}

// ---------------------------------------------------------------------------
// Navigation baking
// ---------------------------------------------------------------------------

void Manager::bakeNavMesh(kObject *navObj)
{
    if (!navObj || !scene || !navObj->getHasNavMeshDesc())
        return;

    kNavMeshDesc &desc = navObj->getNavMeshDesc();

    // Area box centred on the nav object (full extents = areaSize).
    navObj->calculateModelMatrix();
    kVec3 center = navObj->getGlobalPosition();
    kVec3 half = desc.areaSize * 0.5f;
    kAABB areaBox(center - half, center + half);

    std::vector<float> verts;
    std::vector<int> tris;

    std::function<void(kObject *)> walk = [&](kObject *node)
    {
        if (!node)
            return;

        // Only static mesh geometry contributes to the walkable surface.
        if (node->getType() == NODE_TYPE_MESH && node->getStatic())
        {
            kMesh *mesh = static_cast<kMesh *>(node);
            mesh->calculateModelMatrix();

            if (!desc.useArea || areaBox.overlaps(mesh->getWorldAABB()))
            {
                kMat4 world = mesh->getModelMatrixWorld();
                std::vector<kVec3> mv = mesh->getVertices();
                std::vector<uint32_t> mi = mesh->getIndices();

                int base = (int)(verts.size() / 3);
                for (const kVec3 &v : mv)
                {
                    kVec3 w = kVec3(world * kVec4(v, 1.0f));
                    verts.push_back(w.x);
                    verts.push_back(w.y);
                    verts.push_back(w.z);
                }
                for (uint32_t idx : mi)
                    tris.push_back(base + (int)idx);
            }
        }
        for (kObject *c : node->getChildren())
            walk(c);
    };
    walk(scene->getRootNode());

    if (verts.empty() || tris.empty())
    {
        std::cerr << "Nav: no static mesh geometry found to bake.\n";
        return;
    }

    // Replace any previous bake for this object.
    clearNavMesh(navObj);

    kNavMesh *nav = new kNavMesh();
    if (nav->bake(verts, tris, desc.config))
    {
        bakedNavMeshes[navObj->getUuid()] = nav;
    }
    else
    {
        std::cerr << "Nav: bake failed.\n";
        delete nav;
    }
}

void Manager::clearNavMesh(kObject *navObj)
{
    if (!navObj)
        return;
    auto it = bakedNavMeshes.find(navObj->getUuid());
    if (it != bakedNavMeshes.end())
    {
        delete it->second;
        bakedNavMeshes.erase(it);
    }
}

void Manager::clearAllNavMeshes()
{
    for (auto &pair : bakedNavMeshes)
        delete pair.second;
    bakedNavMeshes.clear();
}

bool Manager::isNavMeshBaked(kObject *navObj) const
{
    if (!navObj)
        return false;
    auto it = bakedNavMeshes.find(navObj->getUuid());
    return it != bakedNavMeshes.end() && it->second && it->second->isBaked();
}

kNavMesh *Manager::getBakedNavMesh(kObject *navObj) const
{
    if (!navObj)
        return nullptr;
    auto it = bakedNavMeshes.find(navObj->getUuid());
    return it != bakedNavMeshes.end() ? it->second : nullptr;
}

// ---------------------------------------------------------------------------
// Game export
// ---------------------------------------------------------------------------

bool Manager::exportGame(const ExportSettings &s)
{
    if (!projectOpened)
    {
        std::cerr << "Export: no project open.\n";
        return false;
    }
    if (s.outputDir.empty())
    {
        std::cerr << "Export: no output directory.\n";
        return false;
    }

    fs::path templ = s.templateDir;
    if (templ.empty() || !fs::exists(templ))
    {
        std::cerr << "Export: runtime template folder not found: " << s.templateDir << "\n";
        return false;
    }

    std::error_code ec;

    // 1. Ensure compiled bytecode and an up-to-date scene.world.
    buildScripts();
    saveWorld();

    // 2. Prepare output folder.
    fs::path outDir = s.outputDir;
    fs::create_directories(outDir, ec);

    // 3. Copy the runtime template (player exe + dependency runtime libs).
    for (const auto &entry : fs::directory_iterator(templ, ec))
    {
        fs::copy(entry.path(), outDir / entry.path().filename(),
                 fs::copy_options::overwrite_existing | fs::copy_options::recursive, ec);
    }

    // 4. Rename the generic runtime executable to the game name.
    const bool win = (s.platform == 0);
    fs::path runExe = outDir / (win ? "Kemena3DRuntime.exe" : "Kemena3DRuntime");
    fs::path gameExe = outDir / (win ? (s.gameName + ".exe") : s.gameName);
    if (fs::exists(runExe))
        fs::rename(runExe, gameExe, ec);

    // 5. Bundle game data into a temp staging folder, then create .kpak.
    fs::path stagingDir = outDir / "_staging";
    fs::create_directories(stagingDir, ec);

    // Copy scene.world
    if (fs::exists(worldPath))
        fs::copy(worldPath, stagingDir / "scene.world", fs::copy_options::overwrite_existing, ec);

    // Copy Library folders into staging
    auto copyLibFolder = [&](const char *sub)
    {
        fs::path src = projectPath / "Library" / sub;
        if (fs::exists(src))
            fs::copy(src, stagingDir / "Library" / sub,
                     fs::copy_options::overwrite_existing | fs::copy_options::recursive, ec);
    };
    copyLibFolder("ImportedAssets");
    copyLibFolder("Shaders");

    // Scripts: ship compiled bytecode only
    {
        fs::path src = projectPath / "Library" / "Scripts";
        fs::path dst = stagingDir / "Library" / "Scripts";
        if (fs::exists(src))
        {
            fs::create_directories(dst, ec);
            for (const auto &e : fs::directory_iterator(src, ec))
                if (e.path().extension() == ".kbc")
                    fs::copy(e.path(), dst / e.path().filename(),
                             fs::copy_options::overwrite_existing, ec);
        }
    }

    // Native OS cursors: copy referenced cursor files (stored relative to the
    // project Assets folder) into the package and record them in game.config.
    auto copyCursorFile = [&](const std::string &rel) -> std::string
    {
        if (rel.empty())
            return rel;
        std::error_code cec;
        fs::path src(rel);
        if (!src.is_relative())
            return std::string(); // outside the project: cannot be packaged
        fs::path assetSrc = projectPath / "Assets" / src;
        if (!fs::exists(assetSrc, cec) || !fs::is_regular_file(assetSrc, cec))
            return std::string();
        fs::path dst = stagingDir / src;
        fs::create_directories(dst.parent_path(), cec);
        std::error_code copyEc;
        fs::copy_file(assetSrc, dst, fs::copy_options::overwrite_existing, copyEc);
        return copyEc ? std::string() : src.generic_string();
    };

    // Write game.config into staging
    {
        nlohmann::json cfg;
        cfg["title"] = s.title.empty() ? s.gameName : s.title;
        cfg["width"] = s.width;
        cfg["height"] = s.height;
        cfg["fullscreen"] = s.fullscreen;

        nlohmann::json cursors = nlohmann::json::array();
        for (const auto &cd : cursorSettings.cursors)
        {
            if (cd.name.empty())
                continue;
            nlohmann::json cj;
            cj["name"]    = cd.name;
            cj["windows"] = copyCursorFile(cd.windows);
            cj["mac"]     = copyCursorFile(cd.mac);
            cj["linux"]   = copyCursorFile(cd.linux);
            cj["android"] = copyCursorFile(cd.android);
            cj["ios"]     = copyCursorFile(cd.ios);
            cursors.push_back(cj);
        }
        cfg["cursors"] = cursors;

        std::ofstream f(stagingDir / "game.config");
        if (f.is_open())
            f << cfg.dump(4);
    }

    // 6. Create the .kpak package from the staging directory.
    fs::path pakPath = outDir / (s.gameName + ".kpak");
    {
        kPackageWriter writer;
        if (!writer.create(pakPath.string(), stagingDir.string(),
                           kPackageWriter::Compression::Default))
        {
            std::cerr << "Export: failed to create package. Falling back to loose files.\n";
            // Fallback: copy staging contents to data/ folder
            fs::path dataDir = outDir / "data";
            fs::create_directories(dataDir, ec);
            for (const auto &entry : fs::directory_iterator(stagingDir, ec))
            {
                fs::copy(entry.path(), dataDir / entry.path().filename(),
                         fs::copy_options::overwrite_existing | fs::copy_options::recursive, ec);
            }
        }
    }

    // 7. Clean up staging directory.
    fs::remove_all(stagingDir, ec);

    // 8. Per-OS metadata (best-effort). Windows exe icon via rcedit if present.
    if (win && !s.iconPath.empty() && fs::exists(s.iconPath))
    {
        std::string cmd = "rcedit \"" + gameExe.string() +
                          "\" --set-icon \"" + s.iconPath + "\"";
        int r = std::system(cmd.c_str());
        if (r != 0)
            std::cerr << "Export: rcedit icon step skipped (rcedit not found?).\n";
    }

    std::cout << "Export complete: " << outDir << "\n";
    return true;
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Publish Game (new multi-platform system)
// ---------------------------------------------------------------------------

void Manager::collectWorldAssetPaths(const fs::path &worldPath, std::set<kString> &outAssets)
{
    if (!fs::exists(worldPath)) return;

    std::ifstream f(worldPath);
    if (!f.is_open()) return;

    json worldJson;
    try { worldJson = json::parse(f); }
    catch (...) { return; }
    f.close();

    std::function<void(const json&)> walkJson = [&](const json &node)
    {
        if (node.is_object())
        {
            if (node.contains("reference") && node["reference"].is_string())
            {
                kString ref = node["reference"].get<kString>();
                if (!ref.empty())
                    outAssets.insert("Library/ImportedAssets/" + ref + ".glb");
            }
            if (node.contains("material_uuid") && node["material_uuid"].is_string())
            {
                kString matUuid = node["material_uuid"].get<kString>();
                if (!matUuid.empty())
                {
                    auto it = uuidMap.find(matUuid);
                    if (it != uuidMap.end())
                        outAssets.insert(it->second);
                }
            }
            if (node.contains("script_uuid") && node["script_uuid"].is_string())
            {
                kString sid = node["script_uuid"].get<kString>();
                if (!sid.empty())
                    outAssets.insert("Library/Scripts/" + sid + ".kbc");
            }
            for (const auto &[key, val] : node.items())
                walkJson(val);
        }
        else if (node.is_array())
        {
            for (const auto &item : node)
                walkJson(item);
        }
    };

    walkJson(worldJson);
}

// ---------------------------------------------------------------------------
// Publish helpers
// ---------------------------------------------------------------------------

/** @brief Directory containing the running editor executable. */
static fs::path publishExeDir()
{
#ifdef _WIN32
    char buf[MAX_PATH] = {0};
    DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH)
        return fs::path(buf).parent_path();
#endif
    return fs::current_path();
}

/** @brief Finds the built generic player next to the editor or in the source tree. */
static fs::path findRuntimeTemplateFolder()
{
    const char *rels[] = {
        "Kemena3D-Runtime/bin/Release/Kemena3DRuntime.exe",
        "Kemena3D-Runtime/bin/Release/Kemena3DRuntime",
        "Kemena3D-Runtime/bin/Debug/Kemena3DRuntime.exe",
        "Kemena3D-Runtime/bin/Debug/Kemena3DRuntime"};

    std::vector<fs::path> starts = {publishExeDir(), fs::current_path()};
    for (const fs::path &start : starts)
    {
        fs::path dir = start;
        for (int depth = 0; depth < 6; ++depth)
        {
            for (const char *rel : rels)
            {
                std::error_code ec;
                fs::path p = dir / rel;
                if (fs::exists(p, ec))
                    return p.parent_path();
            }
            fs::path parent = dir.parent_path();
            if (parent == dir || parent.empty())
                break;
            dir = parent;
        }
    }
    return {};
}

/** @brief Locates a tool in the Android SDK build-tools directory. */
static fs::path findAndroidBuildTool(const std::string &toolName)
{
#ifdef _WIN32
    std::vector<std::string> sdkRoots;
    const char *envs[] = {"ANDROID_HOME", "ANDROID_SDK_ROOT"};
    for (const char *e : envs)
    {
        const char *v = std::getenv(e);
        if (v != nullptr && *v != '\0')
            sdkRoots.push_back(v);
    }
    const char *profile = std::getenv("USERPROFILE");
    if (profile != nullptr && *profile != '\0')
        sdkRoots.push_back(std::string(profile) + "\\AppData\\Local\\Android\\Sdk");
    sdkRoots.push_back("C:\\Android\\Sdk");
    for (const std::string &root : sdkRoots)
    {
        fs::path buildTools = fs::path(root) / "build-tools";
        std::error_code ec;
        if (!fs::is_directory(buildTools, ec))
            continue;
        std::vector<fs::path> versions;
        for (const auto &entry : fs::directory_iterator(buildTools, ec))
            if (entry.is_directory(ec))
                versions.push_back(entry.path());
        std::sort(versions.begin(), versions.end(),
                  [](const fs::path &a, const fs::path &b)
                  {
                      return a.filename().string() > b.filename().string();
                  });
        for (const auto &dir : versions)
        {
            fs::path p = dir / (toolName + ".bat");
            if (fs::exists(p, ec))
                return p;
            p = dir / (toolName + ".exe");
            if (fs::exists(p, ec))
                return p;
        }
    }
#else
    (void)toolName;
#endif
    return {};
}

static std::string quotePath(const fs::path &p)
{
    return "\"" + p.string() + "\"";
}

/** @brief Runs a shell command. On Windows the whole command is wrapped in
 *  extra quotes so MSVC's system() does not let cmd strip the leading quote of
 *  a quoted executable path (e.g. zipalign under the Android SDK). */
static int runShell(const std::string &cmd)
{
#ifdef _WIN32
    return std::system(("\"" + cmd + "\"").c_str());
#else
    return std::system(cmd.c_str());
#endif
}

/** @brief Injects the game package into a template APK, then aligns and signs it. */
static bool buildAndroidApkFromTemplate(const fs::path &templateApk,
                                        const fs::path &pakPath,
                                        const fs::path &configPath,
                                        const fs::path &outDir,
                                        const fs::path &debugKeystore,
                                        const std::string &gameName,
                                        std::string &message)
{
    std::error_code ec;
    fs::path work = outDir / ("_apk_" + gameName);
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);

#ifdef _WIN32
    std::string extract = "tar -xf " + quotePath(templateApk) + " -C " + quotePath(work);
#else
    std::string extract = "unzip -q -o " + quotePath(templateApk) + " -d " + quotePath(work);
#endif
    if (runShell(extract) != 0)
    {
        message = "Android publish failed: could not extract the template APK.";
        return false;
    }

    // The player may look for the package under the game name, "game.pak" or
    // "data.pak"; provide all of them so any template convention works.
    fs::path assets = work / "assets";
    fs::create_directories(assets, ec);
    for (const char *name : {".pak", "data.pak", "game.pak"})
    {
        std::string filename = std::string(name) == ".pak" ? gameName + ".pak" : std::string(name);
        fs::copy_file(pakPath, assets / filename, fs::copy_options::overwrite_existing, ec);
    }
    if (fs::exists(configPath, ec))
        fs::copy_file(configPath, assets / "game.config", fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
        message = "Android publish failed: could not inject the package into the APK.";
        return false;
    }

    fs::path unsignedApk = outDir / (gameName + "_unsigned.apk");
    fs::remove(unsignedApk, ec);
#ifdef _WIN32
    fs::path zipPath = outDir / (gameName + "_unsigned.zip");
    fs::remove(zipPath, ec);
    // List the top-level entries explicitly: passing "." would prefix every
    // zip entry with "./", which is not valid for an APK.
    std::string entries;
    for (const auto &entry : fs::directory_iterator(work, ec))
        entries += " " + quotePath(entry.path().filename());
    std::string zipCmd = "tar -a -cf " + quotePath(zipPath) + " -C " + quotePath(work) + entries;
    if (runShell(zipCmd) != 0)
    {
        message = "Android publish failed: could not repackage the APK.";
        return false;
    }
    fs::rename(zipPath, unsignedApk, ec);
#else
    std::string zipCmd = "cd " + quotePath(work) + " && zip -qr " + quotePath(unsignedApk) + " .";
    if (runShell(zipCmd) != 0)
    {
        message = "Android publish failed: could not repackage the APK.";
        return false;
    }
#endif
    fs::remove_all(work, ec);
    if (ec || !fs::exists(unsignedApk, ec))
    {
        message = "Android publish failed: could not write the APK.";
        return false;
    }

    fs::path zipalign = findAndroidBuildTool("zipalign");
    fs::path apksigner = findAndroidBuildTool("apksigner");
    fs::path finalApk = outDir / (gameName + ".apk");
    fs::remove(finalApk, ec);
    bool signedOk = false;

    std::cerr << "Publish(Android): zipalign=" << zipalign << " apksigner=" << apksigner << "\n";
    if (!zipalign.empty() && !apksigner.empty())
    {
        fs::path aligned = outDir / (gameName + "_aligned.apk");
        fs::remove(aligned, ec);
        std::string alignCmd = quotePath(zipalign) + " -p -f 4 " +
                               quotePath(unsignedApk) + " " + quotePath(aligned);
        int alignResult = runShell(alignCmd);
        std::cerr << "Publish(Android): zipalign exit=" << alignResult << "\n";
        if (alignResult == 0 && fs::exists(aligned, ec))
        {
            if (!fs::exists(debugKeystore, ec))
            {
                std::string keytool = "keytool";
                const char *jh = std::getenv("JAVA_HOME");
                if (jh != nullptr && *jh != '\0')
                {
                    fs::path kt = fs::path(jh) / "bin" / "keytool.exe";
                    if (fs::exists(kt, ec))
                        keytool = quotePath(kt);
                }
                std::string gen = keytool + " -genkeypair -keystore " + quotePath(debugKeystore) +
                                  " -storepass android -alias androiddebugkey -keypass android" +
                                  " -keyalg RSA -keysize 2048 -validity 10000" +
                                  " -dname \"CN=Android Debug,O=Android,C=US\"";
                std::cerr << "Publish(Android): keytool: " << gen << "\n";
                std::cerr << "Publish(Android): keytool exit=" << runShell(gen) << "\n";
            }
            if (fs::exists(debugKeystore, ec))
            {
                // apksigner.bat needs JAVA_HOME; running apksigner.jar through
                // java on PATH works even when JAVA_HOME is not set.
                fs::path apkSignerJar = apksigner.parent_path() / "lib" / "apksigner.jar";
                std::string signer = fs::exists(apkSignerJar, ec)
                                         ? "java -jar " + quotePath(apkSignerJar)
                                         : quotePath(apksigner);
                std::string signCmd = signer + " sign --ks " + quotePath(debugKeystore) +
                                      " --ks-pass pass:android --key-pass pass:android --out " +
                                      quotePath(finalApk) + " " + quotePath(aligned);
                std::cerr << "Publish(Android): sign: " << signCmd << "\n";
                int signResult = runShell(signCmd);
                std::cerr << "Publish(Android): sign exit=" << signResult << "\n";
                signedOk = (signResult == 0 && fs::exists(finalApk, ec));
            }
            fs::remove(aligned, ec);
        }
    }

    if (!signedOk)
    {
        fs::copy_file(unsignedApk, finalApk, fs::copy_options::overwrite_existing, ec);
        fs::remove(unsignedApk, ec);
        message = "Android APK written unsigned (no signing tools/keystore; sign it before installing): " +
                  finalApk.string();
        return true;
    }
    fs::remove(unsignedApk, ec);
    message = "Android APK signed and written: " + finalApk.string();
    return true;
}

/** @brief Builds the APK from an Android Gradle template project. */
static bool buildAndroidApkFromGradle(const fs::path &projectDir,
                                      const fs::path &pakPath,
                                      const fs::path &configPath,
                                      const fs::path &outDir,
                                      const std::string &gameName,
                                      std::string &message)
{
    std::error_code ec;
    fs::path work = outDir / "_android_project";
    fs::remove_all(work, ec);
    fs::copy(projectDir, work, fs::copy_options::recursive, ec);
    if (ec)
    {
        message = "Android publish failed: could not copy the Gradle project.";
        return false;
    }

    fs::path assets = work / "app" / "src" / "main" / "assets";
    fs::create_directories(assets, ec);
    fs::copy_file(pakPath, assets / (gameName + ".pak"), fs::copy_options::overwrite_existing, ec);
    fs::copy_file(pakPath, assets / "game.pak", fs::copy_options::overwrite_existing, ec);
    fs::copy_file(pakPath, assets / "data.pak", fs::copy_options::overwrite_existing, ec);
    if (fs::exists(configPath, ec))
        fs::copy_file(configPath, assets / "game.config", fs::copy_options::overwrite_existing, ec);

#ifdef _WIN32
    fs::path gradlew = work / "gradlew.bat";
    if (!fs::exists(gradlew, ec))
    {
        message = "Android publish failed: gradlew.bat not found in the template.";
        return false;
    }
    std::string cmd = "cd /d " + quotePath(work) + " && gradlew.bat assembleDebug";
#else
    fs::path gradlew = work / "gradlew";
    if (!fs::exists(gradlew, ec))
    {
        message = "Android publish failed: gradlew not found in the template.";
        return false;
    }
    std::string cmd = "cd " + quotePath(work) + " && chmod +x gradlew && ./gradlew assembleDebug";
#endif
    if (runShell(cmd) != 0)
    {
        message = "Android publish failed: Gradle build failed (check ANDROID_HOME and the template).";
        return false;
    }

    fs::path found;
    fs::path apkRoot = work / "app" / "build" / "outputs" / "apk";
    if (fs::is_directory(apkRoot, ec))
    {
        for (const auto &entry : fs::recursive_directory_iterator(apkRoot, ec))
        {
            if (entry.is_regular_file(ec) && entry.path().extension() == ".apk")
            {
                found = entry.path();
                break;
            }
        }
    }
    if (found.empty())
    {
        message = "Android publish failed: Gradle did not produce an APK.";
        return false;
    }
    fs::path finalApk = outDir / (gameName + ".apk");
    fs::copy_file(found, finalApk, fs::copy_options::overwrite_existing, ec);
    message = "Android APK written: " + finalApk.string();
    return true;
}

bool Manager::publishGame(int platformIdx)
{
    lastPublishMessage.clear();
    if (!projectOpened || platformIdx < 0 || platformIdx >= 4)
    {
        lastPublishMessage = "Publish failed: no project is open.";
        return false;
    }

    PublishSettings &ps = publishSettings;
    PlatformPublishSettings &plat = ps.platforms[platformIdx];
    if (!plat.enabled)
    {
        lastPublishMessage = "Publish failed: this platform is disabled.";
        return false;
    }

    if (plat.gameName.empty())
        plat.gameName = projectName.empty() ? "Game" : projectName;
    if (plat.title.empty())
        plat.title = plat.gameName;

    // Publish directory: prompt when it has not been set yet.
    if (plat.outputDir.empty())
    {
        if (!publishAllowDialogs)
        {
            lastPublishMessage = "Publish failed: publish directory is not set.";
            return false;
        }
        auto sel = pfd::select_folder("Choose publish output folder").result();
        if (sel.empty())
        {
            lastPublishMessage = "Publish cancelled: no publish directory selected.";
            return false;
        }
        plat.outputDir = sel;
    }

    std::error_code ec;
    const bool android = (platformIdx == 1);
    const bool win = (platformIdx == 0);
    fs::path outDir = plat.outputDir;
    fs::create_directories(outDir, ec);

    // ---- Resolve the runtime template --------------------------------------
    fs::path tplPath = plat.templateDir;
    bool androidGradle = false;

    if (tplPath.empty())
    {
        if (!android)
        {
            fs::path detected = findRuntimeTemplateFolder();
            if (!detected.empty())
                tplPath = detected;
        }
        if (tplPath.empty())
        {
            if (!publishAllowDialogs)
            {
                lastPublishMessage = android
                    ? "Android publish failed: no template APK or Gradle project is configured."
                    : "Publish failed: no runtime template was found.";
                return false;
            }
            auto sel = pfd::select_folder(android ? "Choose Android template folder (APK or Gradle project)"
                                                  : "Choose runtime template folder").result();
            if (sel.empty())
            {
                lastPublishMessage = "Publish cancelled: no runtime template selected.";
                return false;
            }
            tplPath = sel;
        }
        plat.templateDir = tplPath.string();
    }

    if (android)
    {
        if (fs::is_directory(tplPath, ec))
        {
            fs::path templateApk = tplPath / "Kemena3DRuntime.apk";
            if (!fs::exists(templateApk, ec))
                templateApk.clear();
            if (templateApk.empty())
            {
                for (const auto &entry : fs::directory_iterator(tplPath, ec))
                {
                    if (entry.is_regular_file(ec) && entry.path().extension() == ".apk")
                    {
                        templateApk = entry.path();
                        break;
                    }
                }
            }
            if (!templateApk.empty())
            {
                tplPath = templateApk;
            }
            else if (fs::exists(tplPath / "gradlew.bat", ec) || fs::exists(tplPath / "gradlew", ec))
            {
                androidGradle = true;
            }
            else
            {
                lastPublishMessage =
                    "Android publish failed: the template must be an .apk, a folder with an .apk, "
                    "or a Gradle project folder.";
                return false;
            }
        }
        if (!androidGradle && !fs::exists(tplPath, ec))
        {
            lastPublishMessage = "Android publish failed: template not found: " + tplPath.string();
            return false;
        }
    }
    else if (!fs::is_directory(tplPath, ec))
    {
        lastPublishMessage = "Publish failed: runtime template folder not found: " + tplPath.string();
        return false;
    }

    buildScripts();
    saveWorld();

    // ---- Stage the world and its assets ------------------------------------
    fs::path stagingDir = outDir / "_staging";
    fs::remove_all(stagingDir, ec);
    fs::create_directories(stagingDir, ec);

    std::set<kString> allAssets;

    if (ps.includeWorlds.empty())
    {
        if (!worldPath.empty() && fs::exists(worldPath))
        {
            fs::copy(worldPath, stagingDir / "scene.world", fs::copy_options::overwrite_existing, ec);
            collectWorldAssetPaths(worldPath, allAssets);
        }
    }
    else
    {
        for (const auto &iw : ps.includeWorlds)
        {
            fs::path worldFile = projectPath / "Assets" / iw;
            if (fs::exists(worldFile))
            {
                fs::path destPath = stagingDir / iw;
                fs::create_directories(destPath.parent_path(), ec);
                fs::copy(worldFile, destPath, fs::copy_options::overwrite_existing, ec);
                collectWorldAssetPaths(worldFile, allAssets);
            }
        }
        if (!ps.defaultLevel.empty())
        {
            fs::path defaultWorld = stagingDir / ps.defaultLevel;
            if (fs::exists(defaultWorld))
            {
                fs::copy(defaultWorld, stagingDir / "scene.world",
                         fs::copy_options::overwrite_existing, ec);
            }
        }
    }

    for (const auto &asset : allAssets)
    {
        fs::path src = projectPath / "Assets" / asset;
        fs::path dst = stagingDir / asset;
        if (fs::exists(src))
        {
            fs::create_directories(dst.parent_path(), ec);
            fs::copy(src, dst, fs::copy_options::overwrite_existing, ec);
        }
    }

    // Recursive copy that does not depend on the platform's directory-copy
    // semantics (and creates missing parent folders).
    auto copyTree = [&](const fs::path &srcDir, const fs::path &dstDir)
    {
        std::error_code cec;
        if (!fs::exists(srcDir, cec) || !fs::is_directory(srcDir, cec))
            return;
        fs::create_directories(dstDir, cec);
        for (const auto &entry : fs::recursive_directory_iterator(srcDir, cec))
        {
            if (cec)
                break;
            if (!entry.is_regular_file(cec))
                continue;
            fs::path rel = fs::relative(entry.path(), srcDir, cec);
            fs::path dst = dstDir / rel;
            fs::create_directories(dst.parent_path(), cec);
            fs::copy_file(entry.path(), dst, fs::copy_options::overwrite_existing, cec);
        }
    };

    // Assets are referenced relative to the Assets folder in the VFS, so copy
    // the whole tree to the staging root (materials, textures, prefabs, ...).
    copyTree(projectPath / "Assets", stagingDir);
    copyTree(projectPath / "Library" / "ImportedAssets", stagingDir / "Library" / "ImportedAssets");
    copyTree(projectPath / "Library" / "Terrains", stagingDir / "Library" / "Terrains");
    copyTree(projectPath / "Library" / "Shaders", stagingDir / "Library" / "Shaders");
    copyTree(projectPath / "Library" / "Metadata", stagingDir / "Library" / "Metadata");
    if (fs::exists(projectPath / "Library" / "assets.json"))
        fs::copy_file(projectPath / "Library" / "assets.json", stagingDir / "Library" / "assets.json",
                      fs::copy_options::overwrite_existing, ec);

    {
        fs::path srcDir = projectPath / "Library" / "Scripts";
        fs::path dstDir = stagingDir / "Library" / "Scripts";
        if (fs::exists(srcDir))
        {
            fs::create_directories(dstDir, ec);
            for (const auto &e : fs::directory_iterator(srcDir, ec))
                if (e.path().extension() == ".kbc")
                    fs::copy(e.path(), dstDir / e.path().filename(), fs::copy_options::overwrite_existing, ec);
        }
    }

    {
        nlohmann::json cfg;
        cfg["title"] = plat.title.empty() ? plat.gameName : plat.title;
        cfg["width"] = plat.width;
        cfg["height"] = plat.height;
        cfg["fullscreen"] = plat.fullscreen;
        if (!ps.defaultLevel.empty())
            cfg["default_level"] = ps.defaultLevel;

        // Native OS cursor definitions. Cursor files live under Assets/ and were
        // copied to the package root above, so the stored Assets-relative paths
        // resolve directly through the runtime VFS.
        nlohmann::json cursors = nlohmann::json::array();
        for (const auto &cd : cursorSettings.cursors)
        {
            if (cd.name.empty())
                continue;
            nlohmann::json cj;
            cj["name"]    = cd.name;
            cj["windows"] = cd.windows;
            cj["mac"]     = cd.mac;
            cj["linux"]   = cd.linux;
            cj["android"] = cd.android;
            cj["ios"]     = cd.ios;
            cursors.push_back(cj);
        }
        cfg["cursors"] = cursors;

        std::ofstream cf(stagingDir / "game.config");
        if (cf.is_open())
            cf << cfg.dump(4);
    }
    fs::path configPath = outDir / "game.config";
    fs::copy_file(stagingDir / "game.config", configPath, fs::copy_options::overwrite_existing, ec);

    // ---- Package the staged files into <game>.pak --------------------------
    kPackageWriter::Compression comp = kPackageWriter::Compression::Default;
    if (plat.compression == "None") comp = kPackageWriter::Compression::None;
    else if (plat.compression == "Fast") comp = kPackageWriter::Compression::Fast;
    else if (plat.compression == "Best") comp = kPackageWriter::Compression::Best;

    fs::path pakPath = outDir / (plat.gameName + ".pak");
    {
        kPackageWriter writer;
        if (!writer.create(pakPath.string(), stagingDir.string(), comp))
        {
            fs::remove_all(stagingDir, ec);
            lastPublishMessage = "Publish failed: could not create " + pakPath.string();
            return false;
        }
    }
    fs::remove_all(stagingDir, ec);

    // ---- Platform finalisation ---------------------------------------------
    if (android)
    {
        std::string msg;
        bool ok = false;
        if (androidGradle)
            ok = buildAndroidApkFromGradle(tplPath, pakPath, configPath, outDir, plat.gameName, msg);
        else
            ok = buildAndroidApkFromTemplate(tplPath, pakPath, configPath, outDir,
                                             projectPath / "Config" / "android_debug.keystore",
                                             plat.gameName, msg);
        lastPublishMessage = msg;
        if (!ok)
            lastPublishMessage += "\nPackage still written: " + pakPath.string();
        else
            lastPublishMessage += "\nPackage: " + pakPath.string();
        std::cout << "Publish complete: " << outDir << "\n";
        return ok;
    }

    // Desktop: copy the runtime template next to the package.
    for (const auto &entry : fs::directory_iterator(tplPath, ec))
    {
        fs::copy(entry.path(), outDir / entry.path().filename(),
                 fs::copy_options::overwrite_existing | fs::copy_options::recursive, ec);
    }

    fs::path runExe = outDir / (win ? "Kemena3DRuntime.exe" : "Kemena3DRuntime");
    fs::path gameExe = outDir / (win ? (plat.gameName + ".exe") : plat.gameName);
    if (fs::exists(runExe, ec) && runExe != gameExe)
    {
        fs::remove(gameExe, ec);
        fs::rename(runExe, gameExe, ec);
        if (ec)
        {
            lastPublishMessage = "Publish failed: could not rename the runtime executable (" +
                                 ec.message() + ").";
            return false;
        }
    }
    else if (!fs::exists(runExe, ec) && !fs::exists(gameExe, ec))
    {
        lastPublishMessage = "Publish failed: the template does not contain Kemena3DRuntime.";
        return false;
    }

    if (win && !plat.iconPath.empty() && fs::exists(plat.iconPath))
    {
        std::string cmd = "rcedit " + quotePath(gameExe) + " --set-icon " + quotePath(fs::path(plat.iconPath));
        runShell(cmd);
    }

    const char *platformLabel = win ? "Windows Desktop" : (platformIdx == 2 ? "macOS" : "Linux");
    lastPublishMessage = std::string("Published ") + plat.gameName + " for " + platformLabel +
                         "\nExecutable: " + gameExe.string() +
                         "\nPackage: " + pakPath.string();
    std::cout << "Publish complete: " << outDir << "\n";
    return true;
}
static void applyPlatformPublishJson(Manager::PlatformPublishSettings &plat, const json &pj)
{
    plat.enabled     = pj.value("enabled", plat.enabled);
    plat.gameName    = pj.value("game_name", plat.gameName);
    plat.title       = pj.value("title", plat.title);
    plat.width       = pj.value("width", plat.width);
    plat.height      = pj.value("height", plat.height);
    plat.fullscreen  = pj.value("fullscreen", plat.fullscreen);
    plat.outputDir   = pj.value("output_dir", plat.outputDir);
    plat.templateDir = pj.value("template_dir", plat.templateDir);
    plat.iconPath    = pj.value("icon_path", plat.iconPath);
    plat.compression = pj.value("compression", plat.compression);
    plat.packageName = pj.value("package_name", plat.packageName);
    plat.versionName = pj.value("version_name", plat.versionName);
    plat.versionCode = pj.value("version_code", plat.versionCode);
    plat.orientation = pj.value("orientation", plat.orientation);
}

static json platformPublishJson(const Manager::PlatformPublishSettings &plat)
{
    json pj;
    pj["enabled"]      = plat.enabled;
    pj["game_name"]    = plat.gameName;
    pj["title"]        = plat.title;
    pj["width"]        = plat.width;
    pj["height"]       = plat.height;
    pj["fullscreen"]   = plat.fullscreen;
    pj["output_dir"]   = plat.outputDir;
    pj["template_dir"] = plat.templateDir;
    pj["icon_path"]    = plat.iconPath;
    pj["compression"]  = plat.compression;
    pj["package_name"] = plat.packageName;
    pj["version_name"] = plat.versionName;
    pj["version_code"] = plat.versionCode;
    pj["orientation"]  = plat.orientation;
    return pj;
}

// Platform slot <-> config key mapping. Looked up by name so older project files
// (windows/macos/linux) load into the right slots after Android was added.
static const char *kPublishPlatformKeys[4] = {"windows", "android", "macos", "linux"};

void Manager::loadPublishSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    if (!fs::exists(cfgPath)) return;
    std::ifstream f(cfgPath);
    if (!f.is_open()) return;
    json cfg;
    try { cfg = json::parse(f); } catch (...) { return; }
    f.close();

    PublishSettings &ps = publishSettings;
    if (cfg.contains("publish_settings") && cfg["publish_settings"].is_object())
    {
        const json &pjs = cfg["publish_settings"];
        for (int i = 0; i < 4; ++i)
        {
            if (!pjs.contains(kPublishPlatformKeys[i])) continue;
            const json &pj = pjs[kPublishPlatformKeys[i]];
            if (!pj.is_object()) continue;
            applyPlatformPublishJson(ps.platforms[i], pj);
        }
    }
    if (cfg.contains("publish_worlds") && cfg["publish_worlds"].is_array())
    {
        ps.includeWorlds.clear();
        for (const auto &w : cfg["publish_worlds"])
            if (w.is_string())
                ps.includeWorlds.push_back(w.get<std::string>());
    }
    ps.defaultLevel = cfg.value("default_level", "");
    ps.templateDir = cfg.value("template_dir", "");
}

void Manager::savePublishSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    json cfg;
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open()) { try { cfg = json::parse(f); } catch (...) { cfg = json::object(); } f.close(); }
    }

    PublishSettings &ps = publishSettings;
    json pjs = json::object();
    for (int i = 0; i < 4; ++i)
        pjs[kPublishPlatformKeys[i]] = platformPublishJson(ps.platforms[i]);
    cfg["publish_settings"] = pjs;

    json worldsJson = json::array();
    for (const auto &w : ps.includeWorlds)
        worldsJson.push_back(w);
    cfg["publish_worlds"] = worldsJson;
    cfg["default_level"] = ps.defaultLevel;
    cfg["template_dir"]  = ps.templateDir;

    std::ofstream f(cfgPath);
    if (f.is_open()) f << cfg.dump(4);
}
void Manager::loadInputSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    if (!fs::exists(cfgPath)) return;
    std::ifstream f(cfgPath);
    if (!f.is_open()) return;
    json cfg;
    try { cfg = json::parse(f); } catch (...) { return; }
    f.close();

    inputSettings.actions.clear();
    if (cfg.contains("input_settings") && cfg["input_settings"].is_object())
    {
        const json &ijs = cfg["input_settings"];
        if (ijs.contains("actions") && ijs["actions"].is_array())
        {
            for (const auto &a : ijs["actions"])
            {
                if (!a.is_object()) continue;
                InputActionBinding b;
                b.name = a.value("name", "");
                b.device = a.value("device", (int)INPUT_BINDING_KEYBOARD);
                b.binding = a.value("binding", 0);
                if (!b.name.empty())
                    inputSettings.actions.push_back(b);
            }
        }
    }
}

void Manager::saveInputSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    json cfg;
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open()) { try { cfg = json::parse(f); } catch (...) { cfg = json::object(); } f.close(); }
    }

    json actionsJson = json::array();
    for (const auto &a : inputSettings.actions)
    {
        json aj;
        aj["name"] = a.name;
        aj["device"] = a.device;
        aj["binding"] = a.binding;
        actionsJson.push_back(aj);
    }
    json ijs = json::object();
    ijs["actions"] = actionsJson;
    cfg["input_settings"] = ijs;

    std::ofstream f(cfgPath);
    if (f.is_open()) f << cfg.dump(4);
}

void Manager::loadTagSettings()
{
    tagSettings.tags.clear();
    // Default: a minimal Unity-style set. "(Untagged)" is the built-in empty
    // tag handled by the inspector directly, so it is not listed here.
    tagSettings.tags = { "Player", "Enemy", "MainCamera", "Ground", "Respawn" };
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    if (!fs::exists(cfgPath)) return;
    std::ifstream f(cfgPath);
    if (!f.is_open()) return;
    json cfg;
    try { cfg = json::parse(f); } catch (...) { return; }
    f.close();

    if (cfg.contains("tag_settings") && cfg["tag_settings"].is_object())
    {
        const json &ts = cfg["tag_settings"];
        if (ts.contains("tags") && ts["tags"].is_array())
        {
            tagSettings.tags.clear();
            for (const auto &t : ts["tags"])
                if (t.is_string())
                    tagSettings.tags.push_back(t.get<std::string>());
        }
    }
}

void Manager::saveTagSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    json cfg;
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open()) { try { cfg = json::parse(f); } catch (...) { cfg = json::object(); } f.close(); }
    }

    json tagsJson = json::array();
    for (const auto &t : tagSettings.tags)
        tagsJson.push_back(t);
    json ts = json::object();
    ts["tags"] = tagsJson;
    cfg["tag_settings"] = ts;

    std::ofstream f(cfgPath);
    if (f.is_open()) f << cfg.dump(4);
}

void Manager::loadLayerSettings()
{
    layerSettings.layers.clear();
    // The "Default" layer is always present (index 0).
    layerSettings.layers.push_back("Default");
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    if (!fs::exists(cfgPath)) return;
    std::ifstream f(cfgPath);
    if (!f.is_open()) return;
    json cfg;
    try { cfg = json::parse(f); } catch (...) { return; }
    f.close();

    if (cfg.contains("layer_settings") && cfg["layer_settings"].is_object())
    {
        const json &ls = cfg["layer_settings"];
        if (ls.contains("layers") && ls["layers"].is_array())
        {
            layerSettings.layers.clear();
            for (const auto &l : ls["layers"])
                if (l.is_string())
                    layerSettings.layers.push_back(l.get<std::string>());
        }
    }
    // Guarantee "Default" is first.
    bool hasDefault = false;
    for (const auto &l : layerSettings.layers)
        if (l == "Default") { hasDefault = true; break; }
    if (!hasDefault)
        layerSettings.layers.insert(layerSettings.layers.begin(), "Default");
}

void Manager::saveLayerSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    json cfg;
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open()) { try { cfg = json::parse(f); } catch (...) { cfg = json::object(); } f.close(); }
    }

    json layersJson = json::array();
    for (const auto &l : layerSettings.layers)
        layersJson.push_back(l);
    json ls = json::object();
    ls["layers"] = layersJson;
    cfg["layer_settings"] = ls;

    std::ofstream f(cfgPath);
    if (f.is_open()) f << cfg.dump(4);
}

// ---------------------------------------------------------------------------
// Native OS cursor settings (Project Settings -> Cursors)
// ---------------------------------------------------------------------------

void Manager::loadCursorSettings()
{
    cursorSettings.cursors.clear();
    if (!projectOpened)
    {
        applyCursorSettings();
        return;
    }
    fs::path cfgPath = projectPath / "Config" / "project.json";
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open())
        {
            json cfg;
            try { cfg = json::parse(f); } catch (...) { cfg = json::object(); }
            f.close();

            if (cfg.contains("cursor_settings") && cfg["cursor_settings"].is_object())
            {
                const json &cs = cfg["cursor_settings"];
                if (cs.contains("cursors") && cs["cursors"].is_array())
                {
                    for (const auto &c : cs["cursors"])
                    {
                        if (!c.is_object()) continue;
                        CursorDef def;
                        def.name    = c.value("name", "");
                        def.windows = c.value("windows", "");
                        def.mac     = c.value("mac", "");
                        def.linux   = c.value("linux", "");
                        def.android = c.value("android", "");
                        def.ios     = c.value("ios", "");
                        if (!def.name.empty())
                            cursorSettings.cursors.push_back(def);
                    }
                }
            }
        }
    }
    applyCursorSettings();
}

void Manager::saveCursorSettings()
{
    if (!projectOpened) return;
    fs::path cfgPath = projectPath / "Config" / "project.json";
    json cfg;
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open()) { try { cfg = json::parse(f); } catch (...) { cfg = json::object(); } f.close(); }
    }

    json arr = json::array();
    for (const auto &c : cursorSettings.cursors)
    {
        if (c.name.empty()) continue;
        json cj;
        cj["name"]    = c.name;
        cj["windows"] = c.windows;
        cj["mac"]     = c.mac;
        cj["linux"]   = c.linux;
        cj["android"] = c.android;
        cj["ios"]     = c.ios;
        arr.push_back(cj);
    }
    json cs = json::object();
    cs["cursors"] = arr;
    cfg["cursor_settings"] = cs;

    std::ofstream f(cfgPath);
    if (f.is_open()) f << cfg.dump(4);
}

void Manager::applyCursorSettings()
{
    kCursor::clear();
    if (projectOpened && !projectPath.empty())
        kCursor::setBasePath((projectPath / "Assets").string());
    for (const auto &c : cursorSettings.cursors)
    {
        if (c.name.empty()) continue;
        kCursor::define(c.name, c.windows, c.mac, c.linux, c.android, c.ios);
    }
}

bool Manager::addTag(const std::string &name)
{
    std::string trimmed = name;
    // trim whitespace
    size_t b = trimmed.find_first_not_of(" \t\r\n");
    size_t e = trimmed.find_last_not_of(" \t\r\n");
    if (b == std::string::npos) return false;
    trimmed = trimmed.substr(b, e - b + 1);
    if (trimmed.empty()) return false;

    for (const auto &t : tagSettings.tags)
        if (t == trimmed) return false;

    tagSettings.tags.push_back(trimmed);
    saveTagSettings();
    return true;
}

void Manager::removeTag(const std::string &name)
{
    for (size_t i = 0; i < tagSettings.tags.size(); ++i)
    {
        if (tagSettings.tags[i] == name)
        {
            tagSettings.tags.erase(tagSettings.tags.begin() + i);
            break;
        }
    }
    saveTagSettings();
}

bool Manager::addLayer(const std::string &name)
{
    std::string trimmed = name;
    size_t b = trimmed.find_first_not_of(" \t\r\n");
    size_t e = trimmed.find_last_not_of(" \t\r\n");
    if (b == std::string::npos) return false;
    trimmed = trimmed.substr(b, e - b + 1);
    if (trimmed.empty()) return false;

    for (const auto &l : layerSettings.layers)
        if (l == trimmed) return false;

    if ((int)layerSettings.layers.size() >= kMaxPhysicsLayers)
        return false;

    layerSettings.layers.push_back(trimmed);
    saveLayerSettings();
    return true;
}

void Manager::removeLayer(const std::string &name)
{
    if (name == "Default") return; // never remove the built-in layer
    for (size_t i = 0; i < layerSettings.layers.size(); ++i)
    {
        if (layerSettings.layers[i] == name)
        {
            layerSettings.layers.erase(layerSettings.layers.begin() + i);
            break;
        }
    }
    saveLayerSettings();
}

// ---------------------------------------------------------------------------
// Create New Material asset file
// ---------------------------------------------------------------------------

void Manager::selectProjectAssetByPath(const fs::path &filePath)
{
    if (!panelProject)
        return;
    std::error_code ec;
    kString rel = fs::relative(filePath, projectPath / "Assets", ec).generic_string();
    auto it = uuidMap.find(rel);
    if (it != uuidMap.end())
    {
        panelProject->pendingSelectUuid = it->second;
        panelProject->triggerRefresh();
    }
}

// ---------------------------------------------------------------------------
// Shared "Create" menu items (top menu + Project panel context menu)
// ---------------------------------------------------------------------------

/**
 * @brief Draws the asset-creation menu items shared by every "Create" menu.
 *
 * Both the top Assets > Create menu and the Project panel's right-click Create
 * menu call this so the two lists can never drift apart again.
 */
bool Manager::drawAssetCreateMenuItems()
{
    bool created = false;
    if (ImGui::MenuItem("Folder"))
        { createNewFolder(); created = true; }
    if (ImGui::MenuItem("Shader"))
        { createNewShader(); created = true; }
    if (ImGui::MenuItem("Raw Shader"))
        { createNewRawShader(); created = true; }
    if (ImGui::MenuItem("Material"))
        { createNewMaterial(); created = true; }
    if (ImGui::MenuItem("Volume Material"))
        { createNewVolumeMaterial(); created = true; }
    if (ImGui::MenuItem("Script"))
        { createNewScript(); created = true; }
    if (ImGui::MenuItem("Logic Graph"))
        { createNewLogicGraph(); created = true; }
    ImGui::Separator();
    if (ImGui::MenuItem("Animator"))
        { createNewAnimator(); created = true; }
    if (ImGui::MenuItem("Cinematic"))
        { createNewAnimation(); created = true; }
    if (ImGui::MenuItem("Particle"))
        { createNewParticle(); created = true; }
    if (ImGui::MenuItem("Ingame UI"))
        { createNewGui(); created = true; }
    return created;
}

void Manager::createNewMaterial()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();

    kString baseName = "New Material";
    fs::path filePath = dir / (baseName + ".mat");
    int counter = 1;
    while (fs::exists(filePath))
    {
        filePath = dir / (baseName + " " + std::to_string(counter) + ".mat");
        counter++;
    }

    kString matUuid = generateUuid();

    nlohmann::json mat;
    mat["uuid"] = matUuid;
    mat["shader"] = "Phong";
    mat["diffuse"] = {1.0f, 1.0f, 1.0f};
    mat["ambient"] = {1.0f, 1.0f, 1.0f};
    mat["specular"] = {1.0f, 1.0f, 1.0f};
    mat["emissive"] = {0.0f, 0.0f, 0.0f};
    mat["emissive_power"] = 1.0f;
    mat["shininess"] = 32.0f;
    mat["metallic"] = 0.0f;
    mat["roughness"] = 0.5f;
    mat["glossiness"] = 1.0f;
    mat["uv_tiling"] = {1.0f, 1.0f};
    mat["transparent"] = 0;
    mat["single_sided"] = true;
    mat["cull_back"] = true;
    mat["texture_albedo"] = "";
    mat["texture_normal"] = "";
    mat["texture_specular"] = "";
    mat["texture_glossiness"] = "";
    mat["texture_metallic_roughness"] = "";
    mat["texture_ao"] = "";
    mat["texture_emissive"] = "";

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create material file: " << filePath << "\n";
        return;
    }
    f << mat.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewVolumeMaterial()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Volume Material";
    fs::path filePath = dir / (baseName + ".mat");
    int counter = 1;
    while (fs::exists(filePath))
    {
        filePath = dir / (baseName + " " + std::to_string(counter) + ".mat");
        counter++;
    }

    nlohmann::json mat;
    mat["uuid"] = generateUuid();
    mat["shader"] = "Volume";
    mat["transparent"] = 1;
    mat["single_sided"] = true;
    mat["cull_back"] = true;
    mat["params"] = {
        {"volumeData", ""},
        {"density", 2.0f},
        {"steps", 128},
        {"threshold", 0.05f},
        {"windowMin", 0.0f},
        {"windowMax", 1.0f},
        {"brightness", 1.0f},
        {"tint", {1.0f, 1.0f, 1.0f}}};

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create volume material file: " << filePath << "\n";
        return;
    }
    f << mat.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewRawShader()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Raw Shader";
    fs::path filePath = dir / (baseName + ".glsl");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".glsl");

    // A working unlit, textured template. The `// @var` lines tell the material
    // inspector which uniforms to expose (and which control to draw).
    static const char *kTemplate =
        "// --- VERTEX ---\n"
        "#version 330 core\n"
        "layout(location = 0) in vec3 vertexPosition;\n"
        "layout(location = 2) in vec2 texCoord;\n"
        "uniform mat4 modelMatrix;\n"
        "uniform mat4 viewMatrix;\n"
        "uniform mat4 projectionMatrix;\n"
        "out vec2 texCoordFrag;\n"
        "void main()\n"
        "{\n"
        "    texCoordFrag = texCoord;\n"
        "    gl_Position = projectionMatrix * viewMatrix * modelMatrix * vec4(vertexPosition, 1.0);\n"
        "}\n"
        "\n"
        "// --- FRAGMENT ---\n"
        "#version 330 core\n"
        "in vec2 texCoordFrag;\n"
        "out vec4 fragColor;\n"
        "\n"
        "// Material parameters exposed to the inspector:\n"
        "// @var vec3      tint      Tint\n"
        "// @var sampler2D albedoMap Albedo\n"
        "uniform vec3      tint;\n"
        "uniform sampler2D albedoMap;\n"
        "uniform bool      has_albedoMap;\n"
        "\n"
        "void main()\n"
        "{\n"
        "    vec4 base = has_albedoMap ? texture(albedoMap, texCoordFrag) : vec4(1.0);\n"
        "    fragColor = vec4(tint, 1.0) * base;\n"
        "}\n";

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create shader file: " << filePath << "\n";
        return;
    }
    f << kTemplate;
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewFolder()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Folder";
    fs::path folderPath = dir / baseName;
    int counter = 1;
    while (fs::exists(folderPath))
        folderPath = dir / (baseName + " " + std::to_string(counter++));

    std::error_code ec;
    fs::create_directory(folderPath, ec);
    if (ec)
    {
        std::cerr << "Failed to create folder: " << folderPath << " (" << ec.message() << ")\n";
        return;
    }
    checkAssetChange();

    // Select the new folder. Folders aren't tracked in fileMap/uuidMap; their
    // view node UUID is "Folder_<name>", which is what pendingSelectUuid matches.
    if (panelProject)
    {
        panelProject->pendingSelectUuid = "Folder_" + folderPath.filename().string();
        panelProject->triggerRefresh();
    }
}

void Manager::createNewShader()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Shader";
    fs::path filePath = dir / (baseName + ".shader");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".shader");

    // Seed with a default PBR output node so the graph opens ready to edit.
    kShaderGraph graph;
    graph.uuid = generateUuid();
    graph.name = filePath.stem().string();
    graph.nodes.push_back(graph.makeNode(kShaderNodeType::OutputPBR, 500.0f, 200.0f));

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create shader file: " << filePath << "\n";
        return;
    }
    f << graph.toJson().dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewScript()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Script";
    fs::path filePath = dir / (baseName + ".as");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".as");

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create script file: " << filePath << "\n";
        return;
    }
    f << "// AngelScript — attach to an object's Scripts component in the Inspector.\n"
         "// Host API: getSelf(), getDeltaTime(), print(string), kVec3, kObject.\n\n"
         "void Start()\n"
         "{\n"
         "}\n\n"
         "void Update()\n"
         "{\n"
         "}\n";
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewLogicGraph()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Logic Graph";
    fs::path filePath = dir / (baseName + ".logic");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".logic");

    // Seed with an On Update event so the canvas is not empty.
    kScriptGraph graph;
    graph.uuid = generateUuid();
    graph.name = filePath.stem().string();
    graph.nodes.push_back(graph.makeNode(kScriptNodeType::EventUpdate, 120.0f, 120.0f));

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create logic graph file: " << filePath << "\n";
        return;
    }
    f << graph.toJson().dump(2);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewAnimator()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Animator";
    fs::path filePath = dir / (baseName + ".animator");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".animator");

    // Write a minimal .animator with a default entry state.
    nlohmann::json j;
    j["uuid"] = generateUuid();
    j["name"] = filePath.stem().string();
    j["nextNodeId"] = 3;
    j["nextLinkId"] = 1;
    j["clips"] = nlohmann::json::array();
    j["variables"] = nlohmann::json::array();

    nlohmann::json entryState;
    entryState["id"]        = 1;
    entryState["kind"]      = 0; // AnimStateKind::State
    entryState["name"]      = "Default State";
    entryState["animationUuid"] = "";
    entryState["speed"]     = 1.0f;
    entryState["loop"]      = true;
    entryState["isDefault"] = true;
    entryState["posX"]      = 300.0f;
    entryState["posY"]      = 200.0f;

    // Any State: always present, source-only (output pin only).
    nlohmann::json anyState;
    anyState["id"]        = 2;
    anyState["kind"]      = 3; // AnimStateKind::AnyState
    anyState["name"]      = "Any State";
    anyState["animationUuid"] = "";
    anyState["speed"]     = 1.0f;
    anyState["loop"]      = true;
    anyState["isDefault"] = false;
    anyState["posX"]      = 40.0f;
    anyState["posY"]      = 40.0f;
    j["states"] = nlohmann::json::array({entryState, anyState});
    j["transitions"] = nlohmann::json::array();

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create animator file: " << filePath << "\n";
        return;
    }
    f << j.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewAnimation()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Cinematic";
    fs::path filePath = dir / (baseName + ".cinematic");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".cinematic");

    // Write a default .cinematic file (scene animation).
    nlohmann::json j;
    j["uuid"]       = generateUuid();
    j["name"]       = filePath.stem().string();
    j["type"]       = "scene";
    j["duration"]   = 5.0f;
    j["fps"]        = 30.0f;
    j["tracks"]     = nlohmann::json::array();
    j["events"]     = nlohmann::json::array();

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create cinematic file: " << filePath << "\n";
        return;
    }
    f << j.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewParticle()
{
    if (!projectOpened)
        return;

    // Seed the file with a default emitter so the new particle asset renders
    // something immediately when played or assigned to a UI Particle widget.
    fs::path filePath = writeDefaultParticleAsset(this, getCurrentDirPath(), "New Particle System");
    if (filePath.empty())
    {
        std::cerr << "Failed to create particle file.\n";
        return;
    }

    selectProjectAssetByPath(filePath);
}

void Manager::createNewGui()
{
    if (!projectOpened)
        return;

    fs::path dir = getCurrentDirPath();
    kString baseName = "New Ingame UI";
    fs::path filePath = dir / (baseName + ".ui");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".ui");

    // Minimal .ui document: one full-canvas panel with a centred title label.
    // Matches the schema written by PanelGui (see GuiLayout::toJson).
    const int canvasW = 1920;
    const int canvasH = 1080;

    nlohmann::json panel;
    panel["id"] = 1;
    panel["parentId"] = -1;
    panel["type"] = "Panel";
    panel["name"] = "Panel";
    panel["x"] = 0.0f; panel["y"] = 0.0f;
    panel["width"] = (float)canvasW; panel["height"] = (float)canvasH;
    panel["anchor"] = 0;
    panel["rotation"] = 0.0f; panel["scale"] = 1.0f;
    panel["shearX"] = 0.0f; panel["shearY"] = 0.0f;
    panel["tiltX"] = 0.0f; panel["tiltY"] = 0.0f; panel["tiltZ"] = 0.0f;
    panel["opacity"] = 1.0f;
    panel["visible"] = true; panel["interactable"] = true;
    panel["color"] = nlohmann::json::array({ 0.0f, 0.0f, 0.0f, 0.0f });
    panel["textColor"] = nlohmann::json::array({ 1.0f, 1.0f, 1.0f, 1.0f });
    panel["borderColor"] = nlohmann::json::array({ 0.35f, 0.38f, 0.42f, 1.0f });
    panel["borderWidth"] = 0.0f; panel["cornerRadius"] = 0.0f;
    panel["fillBackground"] = true; panel["showBorder"] = false;
    panel["sliceLeft"] = 8.0f; panel["sliceRight"] = 8.0f;
    panel["sliceTop"] = 8.0f; panel["sliceBottom"] = 8.0f;
    panel["showCorners"] = true;
    panel["text"] = "Text"; panel["fontSize"] = 16.0f;
    panel["textAlign"] = 1; panel["wordWrap"] = false;
    panel["textureUuid"] = ""; panel["imageMode"] = 0; panel["fillAmount"] = 1.0f;
    panel["scrollDirection"] = 0; panel["showScrollbar"] = true; panel["scrollPosition"] = 0.0f;
    panel["minValue"] = 0.0f; panel["maxValue"] = 1.0f; panel["value"] = 0.5f;
    panel["checked"] = true; panel["vertical"] = false;

    nlohmann::json title;
    title["id"] = 2;
    title["parentId"] = 1;
    title["type"] = "Text";
    title["name"] = "Title";
    title["x"] = 0.0f; title["y"] = 40.0f;
    title["width"] = (float)canvasW; title["height"] = 64.0f;
    title["anchor"] = 1; // Top
    title["rotation"] = 0.0f; title["scale"] = 1.0f;
    title["shearX"] = 0.0f; title["shearY"] = 0.0f;
    title["tiltX"] = 0.0f; title["tiltY"] = 0.0f; title["tiltZ"] = 0.0f;
    title["opacity"] = 1.0f;
    title["visible"] = true; title["interactable"] = true;
    title["color"] = nlohmann::json::array({ 0.2f, 0.22f, 0.26f, 1.0f });
    title["textColor"] = nlohmann::json::array({ 1.0f, 1.0f, 1.0f, 1.0f });
    title["borderColor"] = nlohmann::json::array({ 0.35f, 0.38f, 0.42f, 1.0f });
    title["borderWidth"] = 0.0f; title["cornerRadius"] = 0.0f;
    title["fillBackground"] = false; title["showBorder"] = false;
    title["sliceLeft"] = 8.0f; title["sliceRight"] = 8.0f;
    title["sliceTop"] = 8.0f; title["sliceBottom"] = 8.0f;
    title["showCorners"] = true;
    title["text"] = "New Ingame UI"; title["fontSize"] = 40.0f;
    title["textAlign"] = 1; title["wordWrap"] = false;
    title["textureUuid"] = ""; title["imageMode"] = 0; title["fillAmount"] = 1.0f;
    title["scrollDirection"] = 0; title["showScrollbar"] = true; title["scrollPosition"] = 0.0f;
    title["minValue"] = 0.0f; title["maxValue"] = 1.0f; title["value"] = 0.5f;
    title["checked"] = true; title["vertical"] = false;

    nlohmann::json j;
    j["uuid"] = generateUuid();
    j["name"] = filePath.stem().string();
    j["version"] = 1;
    j["canvasWidth"] = canvasW;
    j["canvasHeight"] = canvasH;
    j["canvasColor"] = nlohmann::json::array({ 0.10f, 0.11f, 0.13f, 1.0f });
    j["showCanvasGrid"] = true;
    j["nextId"] = 3;
    j["widgets"] = nlohmann::json::array({ panel, title });

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create UI file: " << filePath << "\n";
        return;
    }
    f << j.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createNewAnimationFromMesh(const kString &meshUuid, const fs::path &meshPath)
{
    if (!projectOpened)
        return;

    // Create the .animation file in the same folder as the mesh
    fs::path dir = meshPath.parent_path();
    kString baseName = meshPath.stem().string() + " Animation";
    fs::path filePath = dir / (baseName + ".animation");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".animation");

    // End the clip at the source file's longest animation instead of assuming
    // 30 frames. Fallback remains 30 when the source has no animation.
    int endFrame = getMaxAnimationFrames(meshPath);

    // Write a mesh-linked .animation file.
    nlohmann::json j;
    j["uuid"]       = generateUuid();
    j["name"]       = filePath.stem().string();
    j["type"]       = "mesh";
    j["meshUuid"]   = meshUuid;
    j["startFrame"] = 0;
    j["endFrame"]   = endFrame;
    // Root-motion extraction options (off by default). When enabled, scripts
    // can read the corresponding root-motion delta from the animator and the
    // channel is baked out of the animation preview pose.
    j["rootMotionRotation"]  = false;
    j["rootMotionPositionY"] = false;
    j["rootMotionPositionXZ"] = false;

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create animation file: " << filePath << "\n";
        return;
    }
    f << j.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

void Manager::createMeshInstance(const kString &meshUuid, const fs::path &meshPath)
{
    if (!projectOpened || meshUuid.empty())
        return;

    auto fit = fileMap.find(meshUuid);
    if (fit == fileMap.end() || fit->second.type != "mesh")
        return;

    fs::path sourcePath = projectPath / "Assets" / fit->second.path;
    if (!fs::exists(sourcePath))
    {
        std::cerr << "Create mesh instance failed — source does not exist: " << sourcePath << "\n";
        return;
    }

    fs::path dir = meshPath.empty() ? sourcePath.parent_path() : meshPath.parent_path();
    kString baseName = (meshPath.empty() ? sourcePath.stem() : meshPath.stem()).string();
    fs::path filePath = dir / (baseName + ".inst");
    int counter = 1;
    while (fs::exists(filePath))
        filePath = dir / (baseName + " " + std::to_string(counter++) + ".inst");

    std::error_code ec;
    kString relativeSource = fs::relative(sourcePath, projectPath / "Assets", ec).generic_string();

    // The instance file is intentionally tiny: it links to the source mesh so
    // every copy shares one imported mesh, thumbnail and set of import
    // settings. Rendering can batch all .inst files that resolve to the same
    // source UUID into one hardware-instanced draw.
    nlohmann::json j;
    j["type"]           = "meshInstance";
    j["sourceMeshUuid"] = meshUuid;
    j["sourceMeshFile"] = sourcePath.filename().string();
    j["sourceMeshPath"] = ec ? sourcePath.filename().string() : relativeSource;

    std::ofstream f(filePath);
    if (!f.is_open())
    {
        std::cerr << "Failed to create mesh instance file: " << filePath << "\n";
        return;
    }
    f << j.dump(4);
    f.close();

    checkAssetChange();
    selectProjectAssetByPath(filePath);
}

kString Manager::getMeshInstanceSourceUuid(const kString &instUuid) const
{
    if (instUuid.empty())
        return kString();

    auto fit = fileMap.find(instUuid);
    if (fit == fileMap.end() || fit->second.type != "meshInstance")
        return kString();

    fs::path instPath = projectPath / "Assets" / fit->second.path;
    std::ifstream f(instPath);
    if (!f.is_open())
        return kString();

    try
    {
        nlohmann::json j;
        f >> j;

        kString sourceUuid = j.value("sourceMeshUuid", kString());
        if (!sourceUuid.empty())
            return sourceUuid;

        // Fallback for hand-authored files that only carry the source name.
        kString sourceFile = j.value("sourceMeshFile", kString());
        if (!sourceFile.empty())
        {
            for (const auto &[uuid, info] : fileMap)
            {
                if (info.type == "mesh" &&
                    fs::path(info.path).filename().string() == sourceFile)
                    return uuid;
            }
        }
    }
    catch (const std::exception &)
    {
    }

    return kString();
}

// Carry an asset's UUID to its new path in assets.json after a move/rename.
// Without this, checkAssetChange() (which keys the registry by path) treats the
// file as brand new, assigns a fresh UUID, and orphans the old one — breaking
// every reference to it (materials, generated logic-graph scripts, etc.).
// Handles both a single file (exact match) and a renamed/moved folder (every
// entry whose path is under it gets its prefix rewritten).
static void remapAssetRegistryPath(const fs::path &projectPath,
                                   const fs::path &srcPath, const fs::path &newPath)
{
    std::error_code ec;
    fs::path assetsPath = projectPath / "Assets";
    fs::path assetsJsonFile = projectPath / "Library" / "assets.json";
    std::string oldRel = fs::relative(srcPath, assetsPath, ec).generic_string();
    std::string newRel = fs::relative(newPath, assetsPath, ec).generic_string();
    if (oldRel.empty() || newRel.empty() || !fs::exists(assetsJsonFile))
        return;

    try
    {
        nlohmann::json j;
        {
            std::ifstream ifs(assetsJsonFile);
            ifs >> j;
        }
        if (!j.contains("files") || !j["files"].is_array())
            return;

        const std::string oldPrefix = oldRel + "/";
        for (auto &entry : j["files"])
        {
            std::string name = entry.value("name", std::string());
            if (name == oldRel)
                entry["name"] = newRel; // the file/folder itself
            else if (name.rfind(oldPrefix, 0) == 0)
                entry["name"] = newRel + name.substr(oldRel.size()); // a child of a renamed folder
        }
        std::ofstream ofs(assetsJsonFile);
        ofs << j.dump(4);
    }
    catch (const std::exception &e)
    {
        std::cerr << "remapAssetRegistryPath: " << e.what() << "\n";
    }
}

bool Manager::moveAsset(const fs::path &srcPath, const fs::path &destDir)
{
    if (!projectOpened || srcPath.empty() || destDir.empty())
        return false;

    std::error_code ec;
    if (!fs::exists(srcPath, ec) || ec)
    {
        std::cerr << "Move failed — source does not exist: " << srcPath << "\n";
        return false;
    }
    if (!fs::is_directory(destDir, ec) || ec)
    {
        std::cerr << "Move failed — destination is not a folder: " << destDir << "\n";
        return false;
    }

    fs::path newPath = destDir / srcPath.filename();
    if (newPath == srcPath)
        return true; // already in that folder

    if (fs::exists(newPath, ec))
    {
        std::cerr << "Move failed — '" << newPath.filename().string()
                  << "' already exists in the target folder.\n";
        return false;
    }

    fs::rename(srcPath, newPath, ec);
    if (ec)
    {
        std::cerr << "Move failed: " << ec.message() << "\n";
        return false;
    }

    // Carry the asset's UUID to its new path so references survive the move.
    remapAssetRegistryPath(projectPath, srcPath, newPath);

    // Keep the Script Editor's open-file path in sync if this file moved.
    if (panelLogicGraph)
        panelLogicGraph->notifyAssetMoved(srcPath.string(), newPath.string());

    // Rebuild Manager::fileMap from the patched assets.json. The moved file now
    // matches an existing path+checksum, so no re-import and the UUID is kept.
    checkAssetChange();
    return true;
}

bool Manager::renameAsset(const fs::path &oldPath, const kString &newName)
{
    if (!projectOpened || newName.empty())
        return false;

    fs::path newPath = oldPath.parent_path() / newName;
    if (newPath == oldPath)
        return true;

    if (fs::exists(newPath))
    {
        std::cerr << "Rename failed — a file named '" << newName << "' already exists.\n";
        return false;
    }

    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    if (ec)
    {
        std::cerr << "Rename failed: " << ec.message() << "\n";
        return false;
    }

    // Terrain rename: also rename the associated _data folder
    if (oldPath.extension() == ".terrain" && panelTerrain)
    {
        panelTerrain->onTerrainFileRenamed(oldPath.string(), newPath.string());
    }

    // Preserve the asset's UUID across the rename so its generated script (for a
    // .logic graph), material references, etc. keep resolving. Without this,
    // checkAssetChange() would assign a fresh UUID and the links break.
    remapAssetRegistryPath(projectPath, oldPath, newPath);

    // Keep the git-tracked settings store keyed by the new path too, so the file
    // keeps its UUID and import settings when the project is moved later on.
    remapImportSettingsStorePath(oldPath, newPath);

    // If the renamed file is open in the Script Editor, update its tracked path
    // so a subsequent Save writes to the new file instead of the old name.
    if (panelLogicGraph)
        panelLogicGraph->notifyAssetMoved(oldPath.string(), newPath.string());

    checkAssetChange();
    return true;
}

bool Manager::duplicateAsset(const fs::path &srcPath)
{
    if (!projectOpened || srcPath.empty() || !fs::exists(srcPath))
        return false;

    const bool isDir = fs::is_directory(srcPath);
    fs::path dir = srcPath.parent_path();
    std::string stem = srcPath.stem().string();
    std::string ext = srcPath.extension().string();

    // Find a free "<stem> copy[ N][.ext]" name.
    auto candidate = [&](int n) -> fs::path
    {
        std::string base = stem + " copy" + (n > 1 ? " " + std::to_string(n) : "");
        return isDir ? (dir / base) : (dir / (base + ext));
    };
    int n = 1;
    fs::path dst = candidate(n);
    while (fs::exists(dst))
        dst = candidate(++n);

    std::error_code ec;
    if (isDir)
        fs::copy(srcPath, dst, fs::copy_options::recursive, ec);
    else
        fs::copy_file(srcPath, dst, ec);
    if (ec)
    {
        std::cerr << "Duplicate failed: " << ec.message() << "\n";
        return false;
    }

    // Regenerate the embedded UUID of JSON assets so the copy is independent of
    // the original (notably .logic, whose UUID names its generated script).
    auto regenEmbeddedUuid = [](const fs::path &p)
    {
        std::string e = p.extension().string();
        if (e != ".mat" && e != ".logic" && e != ".shader")
            return;
        try
        {
            nlohmann::json j;
            {
                std::ifstream in(p);
                if (!in.is_open())
                    return;
                in >> j;
            }
            if (j.contains("uuid"))
                j["uuid"] = generateUuid();
            std::ofstream out(p);
            if (out.is_open())
                out << j.dump(4);
        }
        catch (...)
        {
        }
    };
    if (isDir)
    {
        for (auto it = fs::recursive_directory_iterator(dst, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
            if (!ec && it->is_regular_file())
                regenEmbeddedUuid(it->path());
    }
    else
    {
        regenEmbeddedUuid(dst);
    }

    checkAssetChange();
    selectProjectAssetByPath(dst);
    return true;
}

// ---------------------------------------------------------------------------
// Editor panel focus persistence
// ---------------------------------------------------------------------------

namespace
{
/// @brief project.json key for @p panel (see Manager::loadEditorFocusSettings).
const char *focusedPanelKey(Manager::FocusedPanel panel)
{
    switch (panel)
    {
    case Manager::FocusedPanel::Project:   return "project";
    case Manager::FocusedPanel::Hierarchy: return "hierarchy";
    case Manager::FocusedPanel::Scene:     return "scene";
    case Manager::FocusedPanel::Logic:     return "logic";
    case Manager::FocusedPanel::Animator:  return "animator";
    case Manager::FocusedPanel::Particle:  return "particle";
    case Manager::FocusedPanel::Shader:    return "shader";
    case Manager::FocusedPanel::Animation: return "animation";
    case Manager::FocusedPanel::Gui:       return "gui";
    case Manager::FocusedPanel::Prefab:    return "prefab";
    default:                               return "none";
    }
}

/// @brief Reverse of focusedPanelKey().
Manager::FocusedPanel focusedPanelFromKey(const std::string &key)
{
    if (key == "project")   return Manager::FocusedPanel::Project;
    if (key == "hierarchy") return Manager::FocusedPanel::Hierarchy;
    if (key == "scene")     return Manager::FocusedPanel::Scene;
    if (key == "logic")     return Manager::FocusedPanel::Logic;
    if (key == "animator")  return Manager::FocusedPanel::Animator;
    if (key == "particle")  return Manager::FocusedPanel::Particle;
    if (key == "shader")    return Manager::FocusedPanel::Shader;
    if (key == "animation") return Manager::FocusedPanel::Animation;
    if (key == "gui")       return Manager::FocusedPanel::Gui;
    if (key == "prefab")    return Manager::FocusedPanel::Prefab;
    return Manager::FocusedPanel::None;
}

/// @brief ImGui window id focused by main.cpp for @p panel ("" when none).
const char *focusedPanelWindowId(Manager::FocusedPanel panel)
{
    switch (panel)
    {
    case Manager::FocusedPanel::Project:   return "Project";
    case Manager::FocusedPanel::Hierarchy: return "Hierarchy";
    case Manager::FocusedPanel::Scene:     return "World";
    case Manager::FocusedPanel::Logic:     return "Logic Graph";
    case Manager::FocusedPanel::Animator:  return "AnimatorEditor";
    case Manager::FocusedPanel::Particle:  return "Particle Editor";
    case Manager::FocusedPanel::Shader:    return "Shader";
    case Manager::FocusedPanel::Animation: return "CinematicEditor";
    case Manager::FocusedPanel::Gui:       return "IngameUI";
    case Manager::FocusedPanel::Prefab:    return "Prefab";
    default:                               return "";
    }
}
} // namespace

void Manager::loadEditorFocusSettings()
{
    if (!projectOpened || projectPath.empty())
        return;

    fs::path cfgFile = projectPath / "Config" / "project.json";
    if (!fs::exists(cfgFile))
        return;

    json cfg;
    {
        std::ifstream in(cfgFile);
        if (!in.is_open())
            return;
        try { in >> cfg; }
        catch (...) { return; }
    }

    // Restore the Inspector's context selection and queue the matching window
    // for focus. The layout itself is applied on the *next* frame (see
    // loadProjectWorkspace), so the focus is re-asserted for a few frames by
    // main.cpp — applying it once here would be overwritten when the restored
    // dock layout selects its tab (which is why a saved World focus used to
    // reopen with the IngameUI editor in front).
    lastFocusedPanel = focusedPanelFromKey(cfg.value("last_focused_panel", std::string("none")));
    const char *windowId = focusedPanelWindowId(lastFocusedPanel);
    if (windowId != nullptr && windowId[0] != '\0')
        restoreFocusWindow = windowId;
    else
        restoreFocusWindow.clear();
    armEditorFocusRestore();
}

void Manager::armEditorFocusRestore(int frames)
{
    if (restoreFocusWindow.empty())
    {
        restoreFocusFrames = 0;
        return;
    }
    if (frames < 1)
        frames = 1;
    restoreFocusFrames = frames;
}

void Manager::saveProjectConfig()
{
    if (!projectOpened || projectPath.empty())
        return;

    fs::path cfgDir = projectPath / "Config";
    std::error_code ec;
    fs::create_directories(cfgDir, ec);
    fs::path cfgFile = cfgDir / "project.json";

    try
    {
        json j;
        if (fs::exists(cfgFile))
        {
            std::ifstream in(cfgFile);
            try
            {
                in >> j;
            }
            catch (...)
            {
            }
        }
        // Persist the project name so it survives across sessions.
        if (!projectName.empty())
            j["project_name"] = projectName;
        // Persist the editor's node-gizmo icon size so it is restored when the
        // project is reopened.
        j["icon_gizmo_size"] = iconGizmoSize;
        j["probe_gizmo_size"] = probeGizmoSize;
        // Remember which panel had focus so reopening the project continues in
        // that panel (see loadEditorFocusSettings).
        j["last_focused_panel"] = focusedPanelKey(lastFocusedPanel);
        if (!worldPath.empty() && fs::exists(worldPath))
        {
            std::error_code rel_ec;
            fs::path rel = fs::relative(worldPath, projectPath, rel_ec);
            j["last_world"] = rel_ec ? worldPath.string()
                                     : rel.generic_string();
        }
        else
        {
            j["last_world"] = "";
        }
        std::ofstream out(cfgFile);
        if (out.is_open())
            out << j.dump(4);
    }
    catch (const std::exception &e)
    {
        std::cerr << "saveProjectConfig: " << e.what() << "\n";
    }
}

void Manager::saveGamePanelSettings()
{
    if (!projectOpened || projectPath.empty() || !panelGame)
        return;

    fs::path cfgPath = projectPath / "Config" / "project.json";
    json cfg = json::object();
    if (fs::exists(cfgPath))
    {
        std::ifstream f(cfgPath);
        if (f.is_open())
        {
            try { cfg = json::parse(f); } catch (...) { cfg = json::object(); }
            f.close();
        }
    }

    json gp = json::object();
    gp["aspect_ratio"]    = (int)panelGame->getAspectRatio();
    gp["custom_aspect_w"] = panelGame->getCustomAspectW();
    gp["custom_aspect_h"] = panelGame->getCustomAspectH();
    cfg["game_panel"] = gp;

    std::ofstream f(cfgPath);
    if (f.is_open())
        f << cfg.dump(4);
}

void Manager::loadGamePanelSettings()
{
    // Reset to defaults first so a newly created, or older project without a
    // recorded selection, falls back to Free aspect.
    if (panelGame)
    {
        panelGame->setAspectRatio(GameAspectRatio::Free);
        panelGame->setCustomAspectW(16.0f);
        panelGame->setCustomAspectH(9.0f);

        if (projectOpened && !projectPath.empty())
        {
            fs::path cfgPath = projectPath / "Config" / "project.json";
            if (fs::exists(cfgPath))
            {
                std::ifstream f(cfgPath);
                json cfg;
                if (f.is_open())
                {
                    try { cfg = json::parse(f); } catch (...) { cfg = json::object(); }
                    f.close();
                }
                if (cfg.contains("game_panel") && cfg["game_panel"].is_object())
                {
                    const json &gp = cfg["game_panel"];
                    int ar = gp.value("aspect_ratio", 0);
                    if (ar < (int)GameAspectRatio::Free || ar > (int)GameAspectRatio::Custom)
                        ar = (int)GameAspectRatio::Free;
                    panelGame->setAspectRatio((GameAspectRatio)ar);

                    float w = gp.value("custom_aspect_w", 16.0f);
                    float h = gp.value("custom_aspect_h", 9.0f);
                    if (w > 0.0f) panelGame->setCustomAspectW(w);
                    if (h > 0.0f) panelGame->setCustomAspectH(h);
                }
            }
        }
    }
}

fs::path Manager::loadLastWorldPath() const
{
    if (projectPath.empty())
        return {};

    // Preferred: the explicit "last_world" record written by saveWorld.
    fs::path cfgFile = projectPath / "Config" / "project.json";
    if (fs::exists(cfgFile))
    {
        try
        {
            std::ifstream in(cfgFile);
            json j;
            in >> j;
            std::string rel = j.value("last_world", std::string());
            if (!rel.empty())
            {
                fs::path abs = projectPath / rel;
                if (fs::exists(abs))
                    return abs;
            }
        }
        catch (...)
        {
        }
    }

    // Fallback A: any .world file under Assets/. Pick the most-recently-
    // modified one so a project that has multiple .world files surfaces the
    // one the user most likely worked on last.
    fs::path assetsDir = projectPath / "Assets";
    if (fs::exists(assetsDir))
    {
        std::error_code ec;
        fs::path best;
        fs::file_time_type bestTime{};
        for (auto it = fs::recursive_directory_iterator(assetsDir, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec)
                break;
            if (!it->is_regular_file())
                continue;
            if (it->path().extension() != ".world")
                continue;
            auto mt = fs::last_write_time(it->path(), ec);
            if (best.empty() || mt > bestTime)
            {
                best = it->path();
                bestTime = mt;
            }
        }
        if (!best.empty())
            return best;
    }

    // Fallback B: pre-Assets-rule projects kept the world at the project root.
    fs::path legacy = projectPath / "scene.world";
    if (fs::exists(legacy))
        return legacy;

    return {};
}

namespace
{
    // True when `child` lives inside `parent` (or equals a file directly in it).
    // Uses weakly_canonical so the comparison survives relative segments and
    // mixed separators that pfd may return on Windows.
    bool isPathUnder(const fs::path &child, const fs::path &parent)
    {
        std::error_code ec;
        fs::path c = fs::weakly_canonical(child, ec);
        fs::path p = fs::weakly_canonical(parent, ec);
        if (ec)
            return false;
        fs::path rel = c.lexically_relative(p);
        if (rel.empty())
            return false;
        auto it = rel.begin();
        return it != rel.end() && *it != "..";
    }
}

kString Manager::promptWorldSavePath()
{
    if (!projectOpened)
        return "";

    fs::path assetsDir = projectPath / "Assets";
    std::error_code ec;
    fs::create_directories(assetsDir, ec);

    showingMessageBox = true;
    std::string chosen = pfd::save_file(
                             "Save World", assetsDir.string(),
                             {"World Files", "*.world", "All Files", "*"})
                             .result();
    showingMessageBox = false;

    if (chosen.empty())
        return "";

    fs::path p = chosen;
    if (p.extension() != ".world")
        p += ".world";

    if (!isPathUnder(p, assetsDir))
    {
        showingMessageBox = true;
        pfd::message(
            "Invalid Save Location",
            "Worlds can only be saved inside the project's Assets folder.\n\n"
            "Selected:  " +
                p.string() + "\n"
                             "Required:  " +
                assetsDir.string(),
            pfd::choice::ok, pfd::icon::warning)
            .result();
        showingMessageBox = false;
        return "";
    }

    return p.string();
}

// Builds the bundled default skybox using a specific asset manager. Kept as a
// free helper so both the game/preview worlds (game asset manager) and the
// prefab editor (prefab asset manager) can build one in the correct GL context.
static void buildDefaultSkybox(kAssetManager *am, kScene *target)
{
    if (!am || !target)
        return;

    kShader *skyShader = am->loadGlslFromResource("SHADER_SKYBOX");
    kMaterial *skyMat = am->createMaterial(skyShader);
    kTextureCube *skyTex = am->loadTextureCubeFromResource(
        "TEXTURE_SKYBOX_RIGHT", "TEXTURE_SKYBOX_LEFT",
        "TEXTURE_SKYBOX_TOP", "TEXTURE_SKYBOX_BOTTOM",
        "TEXTURE_SKYBOX_FRONT", "TEXTURE_SKYBOX_BACK",
        "cubeMap");
    skyMat->addTexture(skyTex);
    skyMat->setSingleSided(false);

    kMesh *skyMesh = kMeshGenerator::generateCube();
    skyMesh->setMaterial(skyMat);
    target->setSkybox(skyMat, skyMesh);
}

void Manager::applyDefaultSkybox(kScene *target)
{
    buildDefaultSkybox(getAssetManager(), target);
}

void Manager::applyDefaultSkyboxToPrefab()
{
    if (!prefabScene || !prefabAssetManager)
        return;

    // The prefab editor's shaders/textures/VAOs belong to its own driver
    // context. Building the skybox with the *game* asset manager (as
    // applyDefaultSkybox would) yields resource IDs that are invalid in the
    // prefab context, so the sky silently fails to render. Switch to the prefab
    // driver and use the prefab asset manager instead.
    kDriver *savedDriver = kDriver::getCurrent();
    bool switched = false;
    if (prefabRenderer && prefabRenderer->getDriver())
    {
        prefabRenderer->getDriver()->makeCurrent(window);
        kDriver::setCurrent(prefabRenderer->getDriver());
        switched = true;
    }

    buildDefaultSkybox(prefabAssetManager, prefabScene);

    if (switched && savedDriver)
    {
        savedDriver->makeCurrent(window);
        kDriver::setCurrent(savedDriver);
    }
}

void Manager::saveWorld()
{
    if (!projectOpened || !world)
        return;

    fs::path assetsDir = projectPath / "Assets";

    // Untitled, or pointing somewhere it shouldn't be (e.g. an older project
    // that saved scene.world at the project root) — prompt for a new path
    // before writing.
    if (worldPath.empty() || !isPathUnder(worldPath, assetsDir))
    {
        kString chosen = promptWorldSavePath();
        if (chosen.empty())
            return; // cancelled or rejected
        worldPath = chosen;
    }

    // Persist the project's physics layers into the world file so the
    // standalone runtime can restore same-layer-only collision.
    world->setPhysicsLayers(layerSettings.layers);
    json data = world->serialize(1); // skip editor scene at index 0

    // Stamp the editor-side Ingame UI (.ui) object links onto their objects.
    injectUiRefsIntoJson(data);

    // Persist the Game panel's active camera so the Game panel keeps following
    // the same camera (pose, FOV and clip distances) after a reload.
    if (defaultGameCamera != nullptr && defaultGameCamera != editorCamera)
        data["active_camera"] = defaultGameCamera->getUuid();

    // --- Save terrain data alongside the world ---
    // Walk the scene graph to find terrain meshes and save their
    // height/splat data to Library/Terrains/{uuid}.{height,splat}.
    // This works regardless of whether terrainManager is available.
    {
        fs::path libDir = projectPath / "Library" / "Terrains";
        fs::create_directories(libDir);

        std::function<void(kObject *)> walkTerrain = [&](kObject *node)
        {
            kMesh *mesh = dynamic_cast<kMesh *>(node);
            if (mesh && mesh->getSerializeType() == "terrain")
            {
                kString uuid = mesh->getUuid();
                if (!uuid.empty())
                {
                    // Try terrainManager first (has full kTerrain with height data)
                    bool saved = false;
                    if (terrainManager)
                    {
                        for (const auto &pair : terrainManager->getTiles())
                        {
                            kTerrain *tile = pair.second.get();
                            if (tile && tile->getMesh() && tile->getMesh()->getUuid() == uuid)
                            {
                                // Write every owned payload (height, splat, the
                                // .hlayers descriptor+offset blob and .mat)
                                // through the tile itself. Effect-layer names and
                                // parameters live in .hlayers, so saving only the
                                // height/splat pair silently dropped them.
                                if (tile->getHeightFilePath().empty())
                                    tile->createOwnedAssets(libDir.string());
                                tile->saveOwnedAssets();
                                if (tile->getHeightFilePath().empty())
                                {
                                    // No owned paths yet: keep the legacy direct
                                    // writes as a last resort.
                                    tile->saveHeightData((libDir / (uuid + ".height")).string());
                                    tile->saveSplatMap((libDir / (uuid + ".splat")).string());
                                }
                                saved = true;
                                break;
                            }
                        }
                    }
                    if (!saved)
                    {
                        // Fallback: reconstruct height from mesh vertex Y positions.
                        // This is a lossy reconstruction from the GPU vertex data
                        // but preserves the visible shape.
                        const auto &verts = mesh->getVerticesRef();
                        int count = static_cast<int>(verts.size());
                        // Determine height resolution (nearest perfect square)
                        int hRes = static_cast<int>(std::sqrt(static_cast<float>(count)));
                        if (hRes * hRes == count && hRes > 1)
                        {
                            std::vector<float> heights(count);
                            for (int i = 0; i < count; ++i)
                                heights[i] = verts[i].y;
                            std::ofstream hFile(libDir / (uuid + ".height"), std::ios::binary);
                            if (hFile.is_open())
                            {
                                hFile.write(reinterpret_cast<const char *>(heights.data()),
                                            heights.size() * sizeof(float));
                                hFile.close();
                            }
                            // Save a blank splat map (all zeros)
                            std::vector<unsigned char> splat(static_cast<size_t>(hRes) * hRes * 4, 0);
                            stbi_write_png((libDir / (uuid + ".splat")).string().c_str(),
                                           hRes, hRes, 4, splat.data(), hRes * 4);
                        }
                    }

                }
            }
            for (kObject *child : node->getChildren())
                walkTerrain(child);
        };

        for (kScene *s : world->getScenes())
            if (s && s->getRootNode())
                walkTerrain(s->getRootNode());
    }

    // Persist the editor viewport camera so reopening the world restores the
    // same viewpoint (position, orientation, and orbit framing state).
    if (editorCamera)
    {
        kVec3 cp = editorCamera->getPosition();
        kQuat cq = editorCamera->getRotation();
        data["editor_camera"] = {
            {"position", {{"x", cp.x}, {"y", cp.y}, {"z", cp.z}}},
            {"rotation", {{"x", cq.x}, {"y", cq.y}, {"z", cq.z}, {"w", cq.w}}},
            {"orbit_pivot", {{"x", editorCamOrbitPivot.x}, {"y", editorCamOrbitPivot.y}, {"z", editorCamOrbitPivot.z}}},
            {"orbit_distance", editorCamOrbitDistance},
            {"fov", editorCamera->getFOV()},
            {"near_clip", editorCamera->getNearClip()},
            {"far_clip", editorCamera->getFarClip()},
        };
    }

    try
    {
        std::ofstream f(worldPath);
        if (!f.is_open())
        {
            std::cerr << "saveWorld: cannot open " << worldPath << "\n";
            return;
        }
        f << data.dump(4);
        // Also save terrain data if the terrain panel is active
        if (panelTerrain)
            panelTerrain->saveProjectTerrains();

        projectSaved = true;
        worldName = worldPath.stem().string();
        refreshWindowTitle();
        // Record this as the last-opened world so reopening the project
        // auto-loads it.
        saveProjectConfig();
        // Refresh the project panel so the .world file appears immediately.
        if (panelProject)
            panelProject->triggerRefresh();
        std::cout << "World saved: " << worldPath << "\n";
    }
    catch (const std::exception &e)
    {
        std::cerr << "saveWorld: " << e.what() << "\n";
    }
}

void Manager::saveWorldAs(const kString &path)
{
    if (!projectOpened || !world)
        return;

    fs::path p = path;
    if (p.extension() != ".world")
        p += ".world";

    if (!isPathUnder(p, projectPath / "Assets"))
    {
        showingMessageBox = true;
        pfd::message(
            "Invalid Save Location",
            "Worlds can only be saved inside the project's Assets folder.\n\n"
            "Refused:  " +
                p.string(),
            pfd::choice::ok, pfd::icon::warning)
            .result();
        showingMessageBox = false;
        return;
    }

    worldPath = p;
    saveWorld();
}

void Manager::saveWorldAs()
{
    if (!projectOpened || !world)
        return;

    kString chosen = promptWorldSavePath();
    if (chosen.empty())
        return;
    worldPath = chosen;
    saveWorld();
}

static void applyLightIconLoad(kLight *light, kAssetManager *am, const char *gizmoResource)
{
    kShader *shader = am->loadGlslFromResource("SHADER_ICON");
    kMaterial *mat = am->createMaterial(shader);
    mat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND); // blend so the icon's drop shadow / soft edges show
    kTexture2D *tex = am->loadTexture2DFromResource(gizmoResource, "albedoMap",
                                                    kTextureFormat::TEX_FORMAT_RGBA);
    mat->addTexture(tex);
    light->setMaterial(mat);
}

// Resolve an import-child sub-mesh by the index-path produced by
// kObject::serialize (collectSubmeshMaterials). Mirrors that traversal: count
// only import-child siblings, descend per dotted segment.
static kObject *resolveSubmeshByPath(kObject *node, const std::vector<int> &path, size_t depth)
{
    if (!node || depth >= path.size())
        return nullptr;
    int idx = 0;
    for (kObject *c : node->getChildren())
    {
        if (!c->getImportChild())
            continue;
        if (idx == path[depth])
            return (depth + 1 == path.size()) ? c
                                              : resolveSubmeshByPath(c, path, depth + 1);
        ++idx;
    }
    return nullptr;
}

// Tags every mesh in an instance hierarchy with a stable hardware-instancing
// key. The path is derived from child indices, so separately-loaded copies of
// the same .inst asset produce identical keys and batch into one instanced
// draw call per sub-mesh.
static void assignInstanceKeysRec(kObject *node, const kString &sourceUuid,
                                  const kString &path)
{
    if (!node)
        return;

    if (node->getType() == kNodeType::NODE_TYPE_MESH)
        static_cast<kMesh *>(node)->setHardwareInstanced(true, sourceUuid + "|" + path);

    std::vector<kObject *> children = node->getChildren();
    for (size_t i = 0; i < children.size(); ++i)
        assignInstanceKeysRec(children[i], sourceUuid,
                              path + "/" + std::to_string(i));
}

// Restores the physics/character descriptors from a serialized object. Terrain
// tiles return early from loadObjectFromJson before the generic descriptor
// block, so they call this explicitly; keeping it in one place avoids the
// terrain and mesh paths drifting apart.
static void applyPhysicsAndCharacterJson(const json &obj, kObject *target)
{
    if (!target)
        return;

    if (obj.contains("physics") && obj["physics"].is_object())
    {
        const json &phys = obj["physics"];
        kPhysicsObjectDesc &desc = target->getPhysicsDesc();
        desc.shape.type = (kPhysicsShapeType)phys.value("shape_type", 0);
        if (phys.contains("half_extents") && phys["half_extents"].is_object())
        {
            const auto &he = phys["half_extents"];
            desc.shape.halfExtents = kVec3(
                he.value("x", 0.5f), he.value("y", 0.5f), he.value("z", 0.5f));
        }
        if (phys.contains("offset") && phys["offset"].is_object())
        {
            const auto &off = phys["offset"];
            desc.shape.offset = kVec3(
                off.value("x", 0.0f), off.value("y", 0.0f), off.value("z", 0.0f));
        }
        desc.shape.radius = phys.value("radius", 0.5f);
        desc.shape.height = phys.value("height", 1.0f);
        desc.shape.heightSampleCount = phys.value("collision_resolution", 0);
        desc.type = (kPhysicsObjectType)phys.value("body_type", 0);
        desc.mass = phys.value("mass", 1.0f);
        desc.friction = phys.value("friction", 0.5f);
        desc.restitution = phys.value("restitution", 0.0f);
        desc.linearDamping = phys.value("linear_damping", 0.05f);
        desc.angularDamping = phys.value("angular_damping", 0.05f);
        desc.gravityFactor = phys.value("gravity_factor", 1.0f);
        desc.layer = phys.value("layer", std::string("Default"));
        if (phys.contains("offset_position") && phys["offset_position"].is_object())
        {
            const auto &op = phys["offset_position"];
            desc.offsetPosition = kVec3(op.value("x", 0.0f), op.value("y", 0.0f),
                                        op.value("z", 0.0f));
        }
        if (phys.contains("offset_rotation") && phys["offset_rotation"].is_object())
        {
            const auto &orr = phys["offset_rotation"];
            desc.offsetRotation = kQuat(orr.value("w", 1.0f), orr.value("x", 0.0f),
                                        orr.value("y", 0.0f), orr.value("z", 0.0f));
        }
        target->setHasPhysicsDesc(true);
    }

    if (obj.contains("character") && obj["character"].is_object())
    {
        const json &ch = obj["character"];
        kCharacterControllerDesc &cd = target->getCharacterDesc();
        cd.radius = ch.value("radius", 0.3f);
        cd.height = ch.value("height", 1.8f);
        cd.mass = ch.value("mass", 80.0f);
        cd.friction = ch.value("friction", 0.5f);
        cd.gravityFactor = ch.value("gravity_factor", 1.0f);
        cd.slopeLimit = ch.value("slope_limit", 45.0f);
        cd.stepHeight = ch.value("step_height", 0.3f);
        cd.layer = ch.value("layer", std::string("Default"));
        target->setHasCharacterDesc(true);
    }
}

static kObject *loadObjectFromJson(const json &obj, kScene *scene, kWorld *world,
                                   kAssetManager *am, const fs::path &projectPath,
                                   kCamera *editorCamera, kObject *parent,
                                   kTerrainManager *terrainMgr)
{
    std::string type = obj.value("type", "object");
    std::string uuid = obj.value("uuid", "");
    std::string name = obj.value("name", "");
    bool active = obj.value("active", true);

    auto readVec3xyz = [&](const json &j, const char *key, kVec3 def = kVec3(0)) -> kVec3
    {
        if (!j.contains(key))
            return def;
        const auto &v = j[key];
        return kVec3(v.value("x", def.x), v.value("y", def.y), v.value("z", def.z));
    };
    auto readVec3rgb = [&](const json &j, const char *key, kVec3 def = kVec3(1)) -> kVec3
    {
        if (!j.contains(key))
            return def;
        const auto &v = j[key];
        return kVec3(v.value("r", def.x), v.value("g", def.y), v.value("b", def.z));
    };

    kVec3 pos = readVec3xyz(obj, "position");
    kVec3 rotEu = readVec3xyz(obj, "rotation");
    kVec3 scale = readVec3xyz(obj, "scale", kVec3(1.0f));

    // Top-level objects attach to the scene root via scene->add*; nested objects
    // (parent != nullptr) are created standalone and parented manually so they
    // don't end up double-tracked.
    bool topLevel = (parent == nullptr);

    kObject *result = nullptr;

    if (type == "mesh" || type == "terrain")
    {
        std::string refName = obj.value("reference", "");
        std::string fileName = obj.value("file_name", "");
        std::string primitive = obj.value("primitive", "");

        fs::path meshPath;
        if (!refName.empty())
            meshPath = projectPath / "Library" / "ImportedAssets" / (refName + ".glb");
        else if (!fileName.empty())
            meshPath = fs::path(fileName);

        kMesh *mesh = nullptr;
        if (!meshPath.empty() && fs::exists(meshPath))
        {
            mesh = am->loadMesh(meshPath.string());
            // Give the model (and its sub-meshes) the default material so it is
            // never invisible after a load. A stored material_uuid, if any, is
            // re-applied afterwards by reapplyStoredMaterials and overrides this.
            if (mesh && am)
                applyDefaultMaterial(mesh, am);
        }

        // Procedurally-generated primitive (cube / sphere / etc.) — used by
        // res/default.world to seed a startup scene without shipping a model
        // file. Only kicks in when no asset file is present.
        if (!mesh && !primitive.empty())
        {
            if (primitive == "cube")
                mesh = kMeshGenerator::generateCube();
            else if (primitive == "sphere")
                mesh = kMeshGenerator::generateSphere();
            else if (primitive == "cylinder")
                mesh = kMeshGenerator::generateCylinder();
            else if (primitive == "capsule")
                mesh = kMeshGenerator::generateCapsule();
            else if (primitive == "plane")
                mesh = kMeshGenerator::generatePlane();
            if (mesh && am)
                applyDefaultMaterial(mesh, am);
        }

        if (!mesh)
        {
            mesh = new kMesh();
            std::cerr << "loadObjectFromJson: mesh file not found for '" << name << "'\n";
        }

        mesh->setName(name);
        if (!refName.empty())
            mesh->setRefName(refName); // keep asset link for save / re-import
        mesh->setActive(active);
        mesh->setStatic(obj.value("static", false));  // was serialized but never restored
        mesh->setVisible(obj.value("visible", true)); // same: restore on load
        mesh->setCastShadow(obj.value("cast_shadow", true));
        mesh->setReceiveShadow(obj.value("receive_shadow", true));

        // Baked lightmap attached to this mesh (if the world saved one).
        if (obj.contains("lightmap_file") && obj["lightmap_file"].is_string() && am)
        {
            const kString lmFile = obj["lightmap_file"].get<std::string>();
            if (!lmFile.empty())
            {
                const fs::path lmPath = projectPath / lmFile;
                if (fs::exists(lmPath))
                {
                    kTexture2D *lm = am->loadTexture2D(
                        lmPath.string(), "lightmap", kTextureFormat::TEX_FORMAT_SRGBA);
                    if (lm)
                    {
                        mesh->setLightmapTexture(lm);
                        mesh->setLightmapFile(lmFile);
                        mesh->setLightmapScale(obj.value("lightmap_scale", 1.0f));
                        if (obj.contains("lightmap_uv_scale") &&
                            obj["lightmap_uv_scale"].is_array() &&
                            obj["lightmap_uv_scale"].size() >= 2)
                        {
                            mesh->setLightmapUVTransform(
                                kVec2(obj["lightmap_uv_scale"][0].get<float>(),
                                      obj["lightmap_uv_scale"][1].get<float>()),
                                mesh->getLightmapUVOffset());
                        }
                        if (obj.contains("lightmap_uv_offset") &&
                            obj["lightmap_uv_offset"].is_array() &&
                            obj["lightmap_uv_offset"].size() >= 2)
                        {
                            mesh->setLightmapUVTransform(
                                mesh->getLightmapUVScale(),
                                kVec2(obj["lightmap_uv_offset"][0].get<float>(),
                                      obj["lightmap_uv_offset"][1].get<float>()));
                        }
                        mesh->setLightmapUsePrimaryUV(
                            obj.value("lightmap_use_primary_uv", false));
                    }
                }
            }
        }
        if (topLevel)
        {
            scene->addMesh(mesh, uuid);
        }
        else
        {
            mesh->setUuid(uuid.empty() ? generateUuid() : uuid);
            mesh->setParent(parent);
        }

        // For terrain tiles, create a kTerrain object instead of just a mesh.
        if (type == "terrain")
        {
            mesh->setSerializeType("terrain");

            int gx = obj.value("gridX", 0);
            int gz = obj.value("gridZ", 0);

            // Remove the empty mesh we just created (terrain will create its own)
            scene->removeMesh(mesh);
            delete mesh;
            mesh = nullptr;

            // terrainMgr must be non-null at this point — loadWorld pre-initialises
            // it before calling loadObjectFromJson if any terrain objects exist.
            if (!terrainMgr)
            {
                std::cerr << "loadObjectFromJson: terrainMgr is null, cannot create terrain tile\n";
                result = nullptr;
                return result;
            }

            // Terrain payloads are owned by the tile. Point the manager at the
            // Library folder first so createTile() can adopt the paths, then read
            // the tile's own height / splat / height-layer / material files.
            fs::path libDir = projectPath / "Library" / "Terrains";

            kTerrain *tile = terrainMgr->createTile(gx, gz);
            if (tile)
            {
                terrainMgr->setAssetDirectory(libDir.string());

                // The .world stores each tile's own world size. Adopt it instead
                // of trusting the manager initialisation (which took its values
                // from the first terrain object), so opening a project built
                // with a different world size restores every tile correctly.
                const float savedWorldSize = obj.value("worldSize", 0.0f);
                if (savedWorldSize > 0.0f &&
                    std::fabs(savedWorldSize - tile->getWorldSize()) > 1e-4f)
                    tile->setWorldSize(savedWorldSize);

                // The .world records the exact filenames the tile was saved with;
                // adopt them so older projects keep working. kMesh::serialize()
                // historically wrote only heightFile/splatFile, so fall back to
                // the UUID-based names the owned-asset writer uses.
                const kString hName = obj.value("heightFile", "");
                const kString sName = obj.value("splatFile", "");
                const kString hlName = obj.value("heightLayersFile", "");
                const kString mName = obj.value("materialFile", "");
                const kString assetBase = uuid.empty()
                    ? ("terrain_" + std::to_string(gx) + "_" + std::to_string(gz))
                    : uuid;

                tile->adoptOwnedAssetPaths(
                    (libDir / (hName.empty() ? (assetBase + ".height") : hName)).string(),
                    (libDir / (sName.empty() ? (assetBase + ".splat") : sName)).string(),
                    (libDir / (hlName.empty() ? (assetBase + ".hlayers") : hlName)).string(),
                    (libDir / (mName.empty() ? (assetBase + ".mat") : mName)).string());

                tile->loadOwnedAssets();
                tile->reload(true);

                mesh = tile->getMesh();
                if (mesh)
                {
                    // Preserve the original UUID from the .world JSON so the
                    // mesh keeps its identity across save/load cycles.
                    if (!uuid.empty())
                        mesh->setUuid(uuid);

                    mesh->setSerializeType("terrain");
                    mesh->setName(name);
                    mesh->setActive(active);
                    mesh->setStatic(obj.value("static", false));
                    mesh->setVisible(obj.value("visible", true));
                    mesh->setCastShadow(obj.value("cast_shadow", true));
                    mesh->setReceiveShadow(obj.value("receive_shadow", true));
                    if (obj.contains("layer_mask"))
                        mesh->setLayerMask(obj["layer_mask"].get<uint32_t>());
                    // Use force-setters for terrain too — the static flag on the
                    // original mesh (line 3978) may have been set before the
                    // terrain branch deleted it and created a replacement.
                    mesh->setPositionForced(pos);
                    mesh->setRotationForced(kQuat(rotEu));
                    mesh->setScaleForced(scale);

                    // Terrain returns before the generic descriptor block, so the
                    // saved HeightField collider (including its resolution) must be
                    // restored explicitly here.
                    applyPhysicsAndCharacterJson(obj, mesh);
                    // Rebuild the collider sample grid from the loaded height field
                    // at the restored resolution (the samples themselves are not
                    // serialized).
                    if (tile)
                        tile->refreshHeightFieldCollider();

                    // Restore the material UUID from the saved world JSON.
                    // Without this the early return (result = mesh; return result;)
                    // skips the generic material_uuid handling below, and the terrain
                    // mesh would lose its assigned material on reload.
                    if (obj.contains("material_uuid"))
                        mesh->setMaterialUuid(obj["material_uuid"].get<std::string>());
                }
            }
            result = mesh;
            return result;
        }

        // Give the model's import-derived sub-meshes UUIDs so they show
        // uniquely in the hierarchy and can be selected (they remain excluded
        // from serialization via the import-child flag).
        assignImportChildUuidsRec(mesh);

        // Instanced-copy roots carry a marker instead of serializing the whole
        // imported sub-mesh tree. Re-tag the freshly loaded hierarchy so the
        // renderer can batch it with every other copy of this source asset.
        if (obj.value("hardware_instanced", false) && !refName.empty())
            assignInstanceKeysRec(mesh, refName, "0");

        result = mesh;
    }
    else if (type == "light")
    {
        std::string ltStr = obj.value("light_type", "sun");
        kVec3 diff = readVec3rgb(obj, "diffuse", kVec3(1));
        kVec3 spec = readVec3rgb(obj, "specular", kVec3(1));
        float power = obj.value("power", 1.0f);
        float constant = obj.value("constant", 1.0f);
        float linear = obj.value("linear", 0.7f);
        float quadratic = obj.value("quadratic", 1.8f);
        kVec3 dir = readVec3xyz(obj, "direction", kVec3(0, -1, 0));
        float cutOff = obj.value("cut_off", glm::cos(glm::radians(15.0f)));
        float outerCutOff = obj.value("outer_cut_off", glm::cos(glm::radians(20.0f)));
        float lightDistance = obj.value("distance", 0.0f);

        kLight *light = nullptr;
        const char *gizmoRes = "GIZMO_SUN_LIGHT";

        if (topLevel)
        {
            if (ltStr == "point")
            {
                light = scene->addPointLight(pos, diff, spec, uuid);
                gizmoRes = "GIZMO_POINT_LIGHT";
            }
            else if (ltStr == "spot")
            {
                light = scene->addSpotLight(pos, diff, spec, uuid);
                gizmoRes = "GIZMO_SPOT_LIGHT";
            }
            else
            {
                light = scene->addSunLight(pos, dir, diff, spec, uuid);
                gizmoRes = "GIZMO_SUN_LIGHT";
            }
        }
        else
        {
            light = new kLight();
            if (ltStr == "point")
            {
                light->setLightType(kLightType::LIGHT_TYPE_POINT);
                gizmoRes = "GIZMO_POINT_LIGHT";
            }
            else if (ltStr == "spot")
            {
                light->setLightType(kLightType::LIGHT_TYPE_SPOT);
                gizmoRes = "GIZMO_SPOT_LIGHT";
            }
            else
            {
                light->setLightType(kLightType::LIGHT_TYPE_SUN);
                gizmoRes = "GIZMO_SUN_LIGHT";
            }
            light->setDiffuseColor(diff);
            light->setSpecularColor(spec);
            light->setUuid(uuid.empty() ? generateUuid() : uuid);
            light->setParent(parent);
        }

        light->setName(name);
        light->setActive(active);
        light->setPower(power);
        light->setConstant(constant);
        light->setLinear(linear);
        light->setQuadratic(quadratic);
        light->setDirection(dir);
        light->setCutOff(cutOff);
        light->setOuterCutOff(outerCutOff);
        light->setDistance(lightDistance);
        // Projected light texture (cookie/gobo). The UUID is resolved to the
        // actual GPU texture in reapplyStoredMaterialsInWorld once fileMap is
        // available; this also covers later image re-imports.
        light->setLightTextureUuid(obj.value("light_texture", kString("")));
        light->setLightTextureScale(obj.value("light_texture_scale", 1.0f));
        light->setLightTextureScrollSpeed(obj.value("light_texture_scroll_speed", 0.0f));
        {
            kVec2 scrollDir(1.0f, 0.0f);
            if (obj.contains("light_texture_scroll_direction") &&
                obj["light_texture_scroll_direction"].is_object())
            {
                const auto &sd = obj["light_texture_scroll_direction"];
                scrollDir = kVec2(sd.value("x", 1.0f), sd.value("y", 0.0f));
            }
            light->setLightTextureScrollDirection(scrollDir);
        }
        light->setLightTextureColored(obj.value("light_texture_colored", false));
        light->setCastShadows(obj.value("cast_shadows", true));
        light->setShadowDistance(obj.value("shadow_distance", 0.0f));
        if (am)
            applyLightIconLoad(light, am, gizmoRes);

        result = light;
    }
    else if (type == "camera")
    {
        std::string camTypeStr = obj.value("camera_type", "free");
        kCameraType camType = (camTypeStr == "locked") ? kCameraType::CAMERA_TYPE_LOCKED
                                                       : kCameraType::CAMERA_TYPE_FREE;
        kVec3 lookAt = readVec3xyz(obj, "look_at");
        float fov = obj.value("fov", 60.0f);
        float nearClip = obj.value("near_clip", 0.1f);
        float farClip = obj.value("far_clip", 1000.0f);

        kCamera *cam = new kCamera();
        cam->setName(name);
        cam->setActive(active);
        cam->setCameraType(camType);
        cam->setLookAt(lookAt);
        cam->setFOV(fov);
        cam->setNearClip(nearClip);
        cam->setFarClip(farClip);

        cam->setSceneUuid(obj.value("scene_uuid", std::string("")));

        // Planar reflection settings (camera-owned hidden mirror camera).
        cam->setPlanarReflection(obj.value("planar_reflection", false));
        cam->setPlanarReflectStatic(obj.value("planar_reflect_static", true));
        cam->setPlanarReflectDynamic(obj.value("planar_reflect_dynamic", true));
        cam->setPlanarReflectorDirection(
            readVec3xyz(obj, "planar_reflector_direction", kVec3(0.0f, 1.0f, 0.0f)));
        cam->setPlanarReflectorDistance(obj.value("planar_reflector_distance", 1.0f));
        cam->setPlanarClip(obj.value("planar_clip", 0.05f));

        if (obj.contains("screen_effects") && obj["screen_effects"].is_object())
        {
            const auto &fx = obj["screen_effects"];
            kCamera::kScreenEffects effects;
            effects.hdr = fx.value("hdr", false);
            effects.exposure = fx.value("exposure", 1.0f);
            effects.ssao = fx.value("ssao", false);
            effects.ssaoRadius = fx.value("ssao_radius", 0.6f);
            effects.ssaoIntensity = fx.value("ssao_intensity", 1.2f);
            effects.ssr = fx.value("ssr", false);
            effects.ssrPlanarReflection = fx.value("ssr_planar_reflection", false);
            effects.ssrMaxDistance = fx.value("ssr_max_distance", 25.0f);
            effects.ssrSteps = fx.value("ssr_steps", 32);
            effects.ssgi = fx.value("ssgi", false);
            effects.ssgiRadius = fx.value("ssgi_radius", 2.0f);
            effects.ssgiIntensity = fx.value("ssgi_intensity", 1.0f);
            effects.ssaoResolution = fx.value("ssao_resolution", 1.0f);
            effects.ssaoBlur = fx.value("ssao_blur", 1);
            effects.ssgiResolution = fx.value("ssgi_resolution", 0.5f);
            effects.ssgiBlur = fx.value("ssgi_blur", 1);
            effects.ssgiRays = fx.value("ssgi_rays", 24);
            effects.ssgiSteps = fx.value("ssgi_steps", 8);
            effects.ssrResolution = fx.value("ssr_resolution", 1.0f);
            effects.ssrBlur = fx.value("ssr_blur", 1);
            effects.ssrIntensity = fx.value("ssr_intensity", 0.15f);
            effects.ssrThickness = fx.value("ssr_thickness", 1.5f);
            effects.ssrEdgeFade = fx.value("ssr_edge_fade", 0.05f);
            effects.contactShadows = fx.value("contact_shadows", false);
            effects.contactShadowDistance = fx.value("contact_shadow_distance", 0.4f);
            effects.contactShadowIntensity = fx.value("contact_shadow_intensity", 0.5f);
            effects.contactShadowThickness = fx.value("contact_shadow_thickness", 0.25f);
            effects.contactShadowSteps = fx.value("contact_shadow_steps", 12);
            effects.bloom = fx.value("bloom", false);
            effects.bloomThreshold = fx.value("bloom_threshold", 0.8f);
            effects.bloomIntensity = fx.value("bloom_intensity", 0.5f);
            effects.bloomRadius = fx.value("bloom_radius", 2.0f);
            effects.bloomResolution = fx.value("bloom_resolution", 0.5f);
            effects.lensFlare = fx.value("lens_flare", false);
            effects.lensFlareIntensity = fx.value("lens_flare_intensity", 0.4f);
            effects.lensFlareGhosts = fx.value("lens_flare_ghosts", 4);
            effects.lensFlareSpread = fx.value("lens_flare_spread", 1.0f);
            effects.lensDirt = fx.value("lens_dirt", false);
            effects.lensDirtIntensity = fx.value("lens_dirt_intensity", 0.5f);
            effects.lensDirtScale = fx.value("lens_dirt_scale", 1.0f);
            effects.waterDrops = fx.value("water_drops", false);
            effects.waterDropIntensity = fx.value("water_drop_intensity", 1.0f);
            effects.waterDropDensity = fx.value("water_drop_density", 1.0f);
            effects.waterDropSpeed = fx.value("water_drop_speed", 1.0f);
            effects.waterRain = fx.value("water_rain", 0.6f);
            effects.depthOfField = fx.value("depth_of_field", false);
            effects.dofFocusDistance = fx.value("dof_focus_distance", 8.0f);
            effects.dofFocusRange = fx.value("dof_focus_range", 4.0f);
            effects.dofIntensity = fx.value("dof_intensity", 12.0f);
            effects.dofSamples = fx.value("dof_samples", 16);
            effects.motionBlur = fx.value("motion_blur", false);
            effects.motionBlurStrength = fx.value("motion_blur_strength", 1.0f);
            effects.motionBlurSamples = fx.value("motion_blur_samples", 8);
            effects.fogScattering = fx.value("fog_scattering", false);
            effects.fogDensity = fx.value("fog_density", 0.02f);
            effects.fogStart = fx.value("fog_start", 2.0f);
            effects.fogIntensity = fx.value("fog_intensity", 0.6f);
            effects.fogAnisotropy = fx.value("fog_anisotropy", 0.5f);
            effects.fogSunStrength = fx.value("fog_sun_strength", 0.6f);
            effects.fogVolumetric = fx.value("fog_volumetric", false);
            effects.fogNoiseScale = fx.value("fog_noise_scale", 0.08f);
            effects.fogNoiseStrength = fx.value("fog_noise_strength", 0.55f);
            effects.fogNoiseSpeed = fx.value("fog_noise_speed", 0.05f);
            effects.fogHeightFalloff = fx.value("fog_height_falloff", 0.03f);
            effects.fogMaxDistance = fx.value("fog_max_distance", 100.0f);
            effects.fogSteps = fx.value("fog_steps", 32);
            effects.fogLightStrength = fx.value("fog_light_strength", 1.0f);
            if (fx.contains("fog_color") && fx["fog_color"].is_array() &&
                fx["fog_color"].size() >= 3)
            {
                effects.fogColorR = fx["fog_color"][0].get<float>();
                effects.fogColorG = fx["fog_color"][1].get<float>();
                effects.fogColorB = fx["fog_color"][2].get<float>();
            }
            effects.refraction = fx.value("refraction", false);
            effects.refractionStrength = fx.value("refraction_strength", 0.5f);
            effects.refractionScale = fx.value("refraction_scale", 6.0f);
            effects.refractionSpeed = fx.value("refraction_speed", 0.5f);
            effects.subsurface = fx.value("subsurface", false);
            effects.sssStrength = fx.value("sss_strength", 0.35f);
            effects.sssRadius = fx.value("sss_radius", 8.0f);
            effects.sssSamples = fx.value("sss_samples", 12);
            effects.vignette = fx.value("vignette", false);
            effects.vignetteStrength = fx.value("vignette_strength", 0.5f);
            effects.vignetteRadius = fx.value("vignette_radius", 0.7f);
            effects.vignetteSoftness = fx.value("vignette_softness", 0.3f);
            effects.fisheye = fx.value("fisheye", false);
            effects.fisheyeStrength = fx.value("fisheye_strength", 0.35f);
            effects.fxaa = fx.value("fxaa", false);
            effects.taa = fx.value("taa", false);
            effects.taaBlend = fx.value("taa_blend", 0.85f);
            effects.chromaticAberration = fx.value("chromatic_aberration", false);
            effects.chromaticAberrationIntensity =
                fx.value("chromatic_aberration_intensity", 0.25f);
            effects.filmGrain = fx.value("film_grain", false);
            effects.filmGrainIntensity = fx.value("film_grain_intensity", 0.15f);
            effects.filmGrainSize = fx.value("film_grain_size", 1.0f);
            effects.filmGrainSpeed = fx.value("film_grain_speed", 1.0f);
            effects.godRays = fx.value("god_rays", false);
            effects.godRayIntensity = fx.value("god_ray_intensity", 0.2f);
            effects.godRayThreshold = fx.value("god_ray_threshold", 0.9f);
            effects.godRayDecay = fx.value("god_ray_decay", 0.95f);
            effects.godRaySamples = fx.value("god_ray_samples", 24);
            effects.godRayResolution = fx.value("god_ray_resolution", 0.5f);
            effects.autoExposure = fx.value("auto_exposure", false);
            effects.autoExposureKey = fx.value("auto_exposure_key", 0.18f);
            effects.autoExposureMin = fx.value("auto_exposure_min", 0.1f);
            effects.autoExposureMax = fx.value("auto_exposure_max", 8.0f);
            effects.autoExposureSpeed = fx.value("auto_exposure_speed", 2.0f);
            effects.toneMap = fx.value("tone_map", false);
            effects.toneMapBrightness = fx.value("tone_map_brightness", 1.0f);
            effects.toneMapContrast = fx.value("tone_map_contrast", 1.0f);
            effects.toneMapSaturation = fx.value("tone_map_saturation", 1.0f);
            effects.toneMapHue = fx.value("tone_map_hue", 0.0f);
            effects.toneMapGamma = fx.value("tone_map_gamma", 1.0f);
            effects.toneMapBlack = fx.value("tone_map_black", 0.0f);
            effects.toneMapWhite = fx.value("tone_map_white", 1.0f);
            if (fx.contains("tone_map_color") && fx["tone_map_color"].is_array() &&
                fx["tone_map_color"].size() >= 3)
            {
                effects.toneMapColorR = fx["tone_map_color"][0].get<float>();
                effects.toneMapColorG = fx["tone_map_color"][1].get<float>();
                effects.toneMapColorB = fx["tone_map_color"][2].get<float>();
            }
            if (fx.contains("fog_color") && fx["fog_color"].is_array() &&
                fx["fog_color"].size() >= 3)
            {
                effects.fogColorR = fx["fog_color"][0].get<float>();
                effects.fogColorG = fx["fog_color"][1].get<float>();
                effects.fogColorB = fx["fog_color"][2].get<float>();
            }
            if (fx.contains("sss_color") && fx["sss_color"].is_array() &&
                fx["sss_color"].size() >= 3)
            {
                effects.sssColorR = fx["sss_color"][0].get<float>();
                effects.sssColorG = fx["sss_color"][1].get<float>();
                effects.sssColorB = fx["sss_color"][2].get<float>();
            }
            cam->setScreenEffects(effects);
        }

        if (topLevel)
        {
            scene->addObject(cam, uuid);
        }
        else
        {
            cam->setUuid(uuid.empty() ? generateUuid() : uuid);
            cam->setParent(parent);
        }
        // Cameras always register with the world so they can be selected as game cameras.
        world->addCamera(cam, cam->getUuid());

        // Editor-side gizmo (icon billboard) — the renderer auto-hides it when
        // the camera is also the active view camera.
        if (am)
            applyCameraIcon(cam, am);

        result = cam;
    }
    else if (type == "audio")
    {
        kObject *audioObj = new kObject();
        audioObj->setType(kNodeType::NODE_TYPE_AUDIO);
        audioObj->setName(name);
        audioObj->setActive(active);
        audioObj->setStatic(obj.value("static", false));
        if (topLevel)
        {
            scene->addObject(audioObj, uuid);
        }
        else
        {
            audioObj->setUuid(uuid.empty() ? generateUuid() : uuid);
            audioObj->setParent(parent);
        }
        if (am)
        {
            // Determine icon from JSON before components are loaded:
            // a pure listener (has audio_listeners but no audio_sources)
            // should use the listener icon, not the generic audio icon.
            bool hasListeners = obj.contains("audio_listeners") &&
                                obj["audio_listeners"].is_array() &&
                                !obj["audio_listeners"].empty();
            bool hasSources = obj.contains("audio_sources") &&
                              obj["audio_sources"].is_array() &&
                              !obj["audio_sources"].empty();

            if (hasListeners && !hasSources)
                applyAudioListenerIcon(audioObj, am);
            else
                applyAudioIcon(audioObj, am);
        }
        result = audioObj;
    }
    else if (type == "decal")
    {
        kDecal *decal = new kDecal();
        decal->setName(name);
        decal->setActive(active);
        decal->setStatic(obj.value("static", false));
        decal->setShaderType(obj.value("decal_shader", std::string("flat")));
        decal->setSurfaceOffset(obj.value("decal_offset", 0.01f));
        // Projection-depth fade is opt-in; older files omit it and stay
        // fully opaque across the whole projection volume.
        decal->setFadeByDistance(obj.value("decal_fade", false));
        // The projection volume is derived from the object's transform, so the
        // legacy decal_dir / decal_distance / decal_size keys are ignored.
        // Projection layer mask — which object layers this decal projects onto.
        // Older world files predate this field, so default to all layers.
        decal->setProjectionLayerMask(
            static_cast<uint32_t>(obj.value("decal_layers", 4294967295u)));
        if (topLevel)
        {
            scene->addObject(decal, uuid);
        }
        else
        {
            decal->setUuid(uuid.empty() ? generateUuid() : uuid);
            decal->setParent(parent);
        }
        // No .mat assigned (no material_uuid key): rebuild the built-in default
        // material from the saved shader type so the decal is visible right away.
        // The editor gizmo icon material is always rebuilt (never serialised).
        if (am)
        {
            if (!obj.contains("material_uuid"))
                applyDecalShaderMaterial(decal, am, decal->getShaderType());
            applyDecalIcon(decal, am);
        }
        result = decal;
    }
    else if (type == "light_probe_group")
    {
        kLightProbeGroup *group = new kLightProbeGroup();
        group->setName(name);
        group->setActive(active);
        group->setStatic(obj.value("static", false));
        group->setProbeSize(obj.value("probe_size", group->getProbeSize()));
        group->setProbesVisible(obj.value("probes_visible", true));
        if (topLevel)
            scene->addObject(group, uuid);
        else
        {
            group->setUuid(uuid.empty() ? generateUuid() : uuid);
            group->setParent(parent);
        }
        result = group;
    }
    else if (type == "light_probe")
    {
        kLightProbe *probe = new kLightProbe();
        probe->setName(name);
        probe->setActive(active);
        probe->setStatic(obj.value("static", false));
        probe->setInfluenceRadius(obj.value("influence_radius", 10.0f));
        probe->setAffectLayerMask(obj.value("affect_layer_mask", 0xFFFFFFFFu));
        if (obj.contains("irradiance") && obj["irradiance"].is_array() &&
            obj["irradiance"].size() >= 3)
        {
            probe->setBakedIrradiance(kVec3(obj["irradiance"][0].get<float>(),
                                            obj["irradiance"][1].get<float>(),
                                            obj["irradiance"][2].get<float>()));
        }
        probe->setBaked(obj.value("baked", false));
        if (topLevel)
            scene->addObject(probe, uuid);
        else
        {
            probe->setUuid(uuid.empty() ? generateUuid() : uuid);
            probe->setParent(parent);
        }
        result = probe;
    }
    else if (type == "reflection_probe_group")
    {
        kReflectionProbeGroup *group = new kReflectionProbeGroup();
        group->setName(name);
        group->setActive(active);
        group->setStatic(obj.value("static", false));
        group->setProbeSize(obj.value("probe_size", group->getProbeSize()));
        group->setProbesVisible(obj.value("probes_visible", true));
        group->setStaticMeshOnly(obj.value("static_mesh_only", true));
        if (topLevel)
            scene->addObject(group, uuid);
        else
        {
            group->setUuid(uuid.empty() ? generateUuid() : uuid);
            group->setParent(parent);
        }
        result = group;
    }
    else if (type == "reflection_probe")
    {
        kReflectionProbe *probe = new kReflectionProbe();
        probe->setName(name);
        probe->setActive(active);
        probe->setStatic(obj.value("static", false));
        probe->setInfluenceRadius(obj.value("influence_radius", 10.0f));
        probe->setAffectLayerMask(obj.value("affect_layer_mask", 0xFFFFFFFFu));
        if (topLevel)
            scene->addObject(probe, uuid);
        else
        {
            probe->setUuid(uuid.empty() ? generateUuid() : uuid);
            probe->setParent(parent);
        }

        const kString cubeBase = obj.value("cubemap_file", std::string(""));
        if (!cubeBase.empty() && am)
        {
            const fs::path base = projectPath / cubeBase;
            kTextureCube *cube = am->loadTextureCube(
                (base.string() + "_px.png"), (base.string() + "_nx.png"),
                (base.string() + "_py.png"), (base.string() + "_ny.png"),
                (base.string() + "_pz.png"), (base.string() + "_nz.png"),
                "reflection_probe");
            if (cube)
                probe->setBakedCubemap(cube, cubeBase);
        }
        result = probe;
    }
    else
    {
        // Fallback: if the saved type is "object" but the JSON carries
        // audio-source data (can happen when the engine library was not
        // rebuilt after the NODE_TYPE_AUDIO serialisation was added),
        // promote the object to a proper audio emitter so the inspector
        // shows the Audio Source section and the hierarchy uses the
        // audio icon.
        bool hasAudioSources = obj.contains("audio_sources") &&
                               obj["audio_sources"].is_array() &&
                               !obj["audio_sources"].empty();

        if (hasAudioSources)
        {
            kObject *audioObj = new kObject();
            audioObj->setType(kNodeType::NODE_TYPE_AUDIO);
            audioObj->setName(name);
            audioObj->setActive(active);
            audioObj->setStatic(obj.value("static", false));
            if (topLevel)
                scene->addObject(audioObj, uuid);
            else
            {
                audioObj->setUuid(uuid.empty() ? generateUuid() : uuid);
                audioObj->setParent(parent);
            }
            if (am)
                applyAudioIcon(audioObj, am);
            result = audioObj;
        }
        else
        {
            kObject *empty = new kObject();
            empty->setName(name);
            empty->setActive(active);
            empty->setStatic(obj.value("static", false));
            if (topLevel)
                scene->addObject(empty, uuid);
            else
            {
                empty->setUuid(uuid.empty() ? generateUuid() : uuid);
                empty->setParent(parent);
            }
            result = empty;
        }
    }

    if (result)
    {
        // Use force-setters so the initial transform is always restored on load,
        // even when the object is marked as static (the static guard only blocks
        // runtime modifications — deserialization must always succeed).
        result->setPositionForced(pos);
        result->setRotationForced(kQuat(glm::radians(rotEu)));
        result->setScaleForced(scale);

        // User-defined tags: prefer the multi-tag array, falling back to the
        // legacy single "tag" string. Layer bitmask defaults to "Default".
        if (obj.contains("tags") && obj["tags"].is_array())
        {
            std::vector<kString> loadedTags;
            for (const auto &t : obj["tags"])
                if (t.is_string())
                    loadedTags.push_back(t.get<std::string>());
            result->setTags(loadedTags);
        }
        else if (obj.contains("tag") && obj["tag"].is_string())
        {
            result->setTag(obj["tag"].get<std::string>());
        }
        result->setLayerMask(obj.value("layer_mask", 1u));

        // Prefab linkage — only set when present in JSON, otherwise stays empty.
        if (obj.contains("prefab_ref"))
            result->setPrefabRef(obj["prefab_ref"].get<std::string>());
        if (obj.contains("template_uuid"))
            result->setTemplateUuid(obj["template_uuid"].get<std::string>());

        // Assigned material asset UUID. Only the reference is restored here; the
        // runtime material is rebuilt afterwards by Manager::reapplyStoredMaterials
        // (which has the fileMap needed to resolve the UUID to a .mat path).
        if (obj.contains("material_uuid"))
            result->setMaterialUuid(obj["material_uuid"].get<std::string>());

        // Assigned animator asset UUID.
        if (obj.contains("animator_ref"))
            result->setAnimatorRef(obj["animator_ref"].get<std::string>());

        // Editor gizmo — shape plus its own offset transform (independent of
        // the object's pivot). Only present when a shape was configured.
        if (obj.contains("gizmo") && obj["gizmo"].is_object())
        {
            const json &gj = obj["gizmo"];
            result->setGizmoShape((kGizmoShape)gj.value("shape", 0));

            if (gj.contains("position") && gj["position"].is_object())
            {
                const auto &gp = gj["position"];
                result->setGizmoOffsetPosition(kVec3(gp.value("x", 0.0f),
                                                     gp.value("y", 0.0f),
                                                     gp.value("z", 0.0f)));
            }
            if (gj.contains("rotation") && gj["rotation"].is_object())
            {
                const auto &gr = gj["rotation"];
                result->setGizmoOffsetRotation(kQuat(glm::radians(
                    kVec3(gr.value("x", 0.0f), gr.value("y", 0.0f), gr.value("z", 0.0f)))));
            }
            if (gj.contains("scale") && gj["scale"].is_object())
            {
                const auto &gs = gj["scale"];
                result->setGizmoOffsetScale(kVec3(gs.value("x", 1.0f),
                                                  gs.value("y", 1.0f),
                                                  gs.value("z", 1.0f)));
            }

            // The image-gizmo billboard material is never serialized — rebuild
            // it here so the icon shows immediately after load.
            if (result->getGizmoShape() == kGizmoShape::GIZMO_SHAPE_IMAGE && am)
                applyEmptyGizmoIcon(result, am);
        }

        // Per-sub-mesh overrides for import-derived sub-meshes. Each entry holds
        // only the fields the user changed (material, active, visible, static,
        // shadows). The material UUID is applied later by reapplyStoredMaterials
        // (it recurses import-children); the flags are applied here.
        if (obj.contains("submesh_materials") && obj["submesh_materials"].is_array())
        {
            for (const json &sm : obj["submesh_materials"])
            {
                std::string ps = sm.value("path", std::string(""));
                if (ps.empty())
                    continue;

                std::vector<int> path;
                std::stringstream ss(ps);
                std::string seg;
                while (std::getline(ss, seg, '.'))
                    if (!seg.empty())
                        path.push_back(std::stoi(seg));

                kObject *sub = resolveSubmeshByPath(result, path, 0);
                if (!sub)
                    continue;

                if (sm.contains("material_uuid"))
                    sub->setMaterialUuid(sm["material_uuid"].get<std::string>());
                if (sm.contains("active"))
                    sub->setActive(sm["active"].get<bool>());
                if (sm.contains("static"))
                    sub->setStatic(sm["static"].get<bool>());
                if (kMesh *subMesh = dynamic_cast<kMesh *>(sub))
                {
                    if (sm.contains("visible"))
                        subMesh->setVisible(sm["visible"].get<bool>());
                    if (sm.contains("cast_shadow"))
                        subMesh->setCastShadow(sm["cast_shadow"].get<bool>());
                    if (sm.contains("receive_shadow"))
                        subMesh->setReceiveShadow(sm["receive_shadow"].get<bool>());
                }
            }
        }

        // Physics body descriptor — fields mirror kPhysicsObjectDesc; missing
        // fields fall back to descriptor defaults.
        if (obj.contains("physics") && obj["physics"].is_object())
        {
            const json &phys = obj["physics"];
            kPhysicsObjectDesc &desc = result->getPhysicsDesc();
            desc.shape.type = (kPhysicsShapeType)phys.value("shape_type", 0);
            if (phys.contains("half_extents") && phys["half_extents"].is_object())
            {
                const auto &he = phys["half_extents"];
                desc.shape.halfExtents = kVec3(
                    he.value("x", 0.5f), he.value("y", 0.5f), he.value("z", 0.5f));
            }
            if (phys.contains("offset") && phys["offset"].is_object())
            {
                const auto &off = phys["offset"];
                desc.shape.offset = kVec3(
                    off.value("x", 0.0f), off.value("y", 0.0f), off.value("z", 0.0f));
            }
            desc.shape.radius = phys.value("radius", 0.5f);
            desc.shape.height = phys.value("height", 1.0f);
            // HeightField collider resolution requested in the Terrain panel.
            desc.shape.heightSampleCount = phys.value("collision_resolution", 0);
            desc.type = (kPhysicsObjectType)phys.value("body_type", 0);
            desc.mass = phys.value("mass", 1.0f);
            desc.friction = phys.value("friction", 0.5f);
            desc.restitution = phys.value("restitution", 0.0f);
            desc.linearDamping = phys.value("linear_damping", 0.05f);
            desc.angularDamping = phys.value("angular_damping", 0.05f);
            desc.gravityFactor = phys.value("gravity_factor", 1.0f);
            desc.layer = phys.value("layer", std::string("Default"));
            // Collider offset from the object's pivot (older files omit these).
            if (phys.contains("offset_position") && phys["offset_position"].is_object())
            {
                const auto &op = phys["offset_position"];
                desc.offsetPosition = kVec3(op.value("x", 0.0f), op.value("y", 0.0f),
                                            op.value("z", 0.0f));
            }
            if (phys.contains("offset_rotation") && phys["offset_rotation"].is_object())
            {
                const auto &orr = phys["offset_rotation"];
                desc.offsetRotation = kQuat(orr.value("w", 1.0f), orr.value("x", 0.0f),
                                            orr.value("y", 0.0f), orr.value("z", 0.0f));
            }
            result->setHasPhysicsDesc(true);
        }

        // Character controller descriptor.
        if (obj.contains("character") && obj["character"].is_object())
        {
            const json &ch = obj["character"];
            kCharacterControllerDesc &cd = result->getCharacterDesc();
            cd.radius = ch.value("radius", 0.3f);
            cd.height = ch.value("height", 1.8f);
            cd.mass = ch.value("mass", 80.0f);
            cd.friction = ch.value("friction", 0.5f);
            cd.gravityFactor = ch.value("gravity_factor", 1.0f);
            cd.slopeLimit = ch.value("slope_limit", 45.0f);
            cd.stepHeight = ch.value("step_height", 0.3f);
            cd.layer = ch.value("layer", std::string("Default"));
            result->setHasCharacterDesc(true);
        }

        // Navigation surface descriptor (bake settings only).
        if (obj.contains("navmesh_surface") && obj["navmesh_surface"].is_object())
        {
            const json &nm = obj["navmesh_surface"];
            kNavMeshDesc &nd = result->getNavMeshDesc();
            nd.useArea = nm.value("use_area", false);
            if (nm.contains("area_size") && nm["area_size"].is_object())
            {
                const auto &as = nm["area_size"];
                nd.areaSize = kVec3(as.value("x", 20.0f), as.value("y", 10.0f), as.value("z", 20.0f));
            }
            nd.config.cellSize = nm.value("cell_size", 0.3f);
            nd.config.cellHeight = nm.value("cell_height", 0.2f);
            nd.config.agentHeight = nm.value("agent_height", 2.0f);
            nd.config.agentRadius = nm.value("agent_radius", 0.6f);
            nd.config.agentMaxClimb = nm.value("agent_max_climb", 0.9f);
            nd.config.agentMaxSlope = nm.value("agent_max_slope", 45.0f);
            nd.config.tileSize = nm.value("tile_size", 48.0f);
            result->setHasNavMeshDesc(true);
        }

        // Script components — restore each AngelScript attachment. The runtime
        // module is built later (on Play) by kWorld::startScripts().
        if (obj.contains("script") && obj["script"].is_array())
        {
            for (const auto &sj : obj["script"])
            {
                kScript s;
                s.uuid = sj.value("uuid", generateUuid());
                s.scriptUuid = sj.value("script_uuid", std::string(""));
                s.fileName = sj.value("file_name", std::string(""));
                s.checksum = sj.value("checksum", std::string(""));
                s.isActive = sj.value("active", true);

                if (sj.contains("variables") && sj["variables"].is_array())
                {
                    for (const auto &vj : sj["variables"])
                    {
                        kScriptVarBinding vb;
                        vb.name      = vj.value("name", std::string(""));
                        vb.typeName  = vj.value("type", std::string(""));
                        vb.valueStr  = vj.value("value_str", std::string(""));
                        vb.valueBool = vj.value("value_bool", false);
                        vb.assigned  = vj.value("assigned", false);
                        if (vj.contains("value") && vj["value"].is_array() &&
                            vj["value"].size() == 3)
                            for (int i = 0; i < 3; ++i)
                                vb.valueFloat[i] = vj["value"][i].get<float>();
                        s.variableBindings.push_back(vb);
                    }
                }

                result->addScript(s);
            }
        }

        // Audio sources — restore each attached audio source descriptor.
        if (obj.contains("audio_sources") && obj["audio_sources"].is_array())
        {
            for (const auto &aj : obj["audio_sources"])
            {
                kAudioSource as;
                as.uuid         = aj.value("uuid", generateUuid());
                as.name         = aj.value("name", std::string("Audio Source"));
                as.audioFile    = aj.value("audio_file", std::string(""));
                as.isActive     = aj.value("active", true);
                as.playOnAwake  = aj.value("play_on_awake", false);
                as.loop         = aj.value("loop", false);
                as.volume       = aj.value("volume", 1.0f);
                as.pitch        = aj.value("pitch", 1.0f);
                as.spatialize   = aj.value("spatialize", true);
                as.attenuationModel = aj.value("attenuation_model", as.attenuationModel);
                as.minDistance  = aj.value("min_distance", 1.0f);
                as.maxDistance  = aj.value("max_distance", 100.0f);
                as.fadeIn       = aj.value("fade_in", 0.0f);
                as.fadeOut      = aj.value("fade_out", 0.0f);
                as.crossFadeTarget = aj.value("cross_fade_target", std::string(""));
                as.crossFadeDuration = aj.value("cross_fade_duration", 0.0f);
                result->addAudioSource(as);
            }
        }

        // Audio listeners — restore each attached audio listener descriptor.
        if (obj.contains("audio_listeners") && obj["audio_listeners"].is_array())
        {
            for (const auto &lj : obj["audio_listeners"])
            {
                kAudioListener al;
                al.uuid    = lj.value("uuid", generateUuid());
                al.isActive = lj.value("active", true);
                result->addAudioListener(al);
            }
        }

        // Particle systems — restore each attached particle descriptor.
        if (obj.contains("particle") && obj["particle"].is_array())
        {
            for (const auto &pj : obj["particle"])
            {
                kParticle p;
                p.uuid           = pj.value("uuid", generateUuid());
                p.name           = pj.value("name", std::string("Particle System"));
                p.isActive       = pj.value("active", true);
                p.looping        = pj.value("looping", true);
                p.maxParticles   = pj.value("max_particles", 100);
                p.emissionRate   = pj.value("emission_rate", 10.0f);
                p.lifetime       = pj.value("lifetime", 2.0f);
                p.gravityScale   = pj.value("gravity_scale", 1.0f);
                p.startSpeed     = pj.value("start_speed", 1.0f);
                p.sizeStart      = pj.value("size_start", 0.1f);
                p.sizeEnd        = pj.value("size_end", 0.0f);
                p.emissionShape  = (kParticle::EmissionShape)pj.value("emission_shape", 0);
                p.texturePath    = pj.value("texture_path", std::string(""));

                // Nested vec3/vec4 objects
                if (pj.contains("start_velocity") && pj["start_velocity"].is_object())
                {
                    const auto &sv = pj["start_velocity"];
                    p.startVelocity = kVec3(sv.value("x", 0.0f), sv.value("y", 1.0f), sv.value("z", 0.0f));
                }
                if (pj.contains("velocity_variance") && pj["velocity_variance"].is_object())
                {
                    const auto &vv = pj["velocity_variance"];
                    p.velocityVariance = kVec3(vv.value("x", 0.1f), vv.value("y", 0.1f), vv.value("z", 0.1f));
                }
                if (pj.contains("color_start") && pj["color_start"].is_object())
                {
                    const auto &cs = pj["color_start"];
                    p.colorStart = kVec4(cs.value("r", 1.0f), cs.value("g", 1.0f), cs.value("b", 1.0f), cs.value("a", 1.0f));
                }
                if (pj.contains("color_end") && pj["color_end"].is_object())
                {
                    const auto &ce = pj["color_end"];
                    p.colorEnd = kVec4(ce.value("r", 1.0f), ce.value("g", 1.0f), ce.value("b", 1.0f), ce.value("a", 0.0f));
                }
                if (pj.contains("shape_size") && pj["shape_size"].is_object())
                {
                    const auto &ss = pj["shape_size"];
                    p.shapeSize = kVec3(ss.value("x", 0.5f), ss.value("y", 0.5f), ss.value("z", 0.5f));
                }

                result->addParticle(p);
            }
        }

        // Recursively load children, parented to this node.
        if (obj.contains("children") && obj["children"].is_array())
        {
            for (const auto &child : obj["children"])
                loadObjectFromJson(child, scene, world, am, projectPath, editorCamera, result);
        }
    }

    // Restore the editor-side Ingame UI (.ui) link carried by this object.
    if (result && obj.contains("ui") && obj["ui"].is_string())
    {
        kString uiUuid = obj["ui"].get<std::string>();
        if (!uiUuid.empty())
        {
            g_objectUiAssets[result->getUuid()] = uiUuid;
            Manager::UiObjectSettings s;
            s.worldSpace       = obj.value("ui_world", false);
            s.interactive      = obj.value("ui_interactive", true);
            s.pixelsPerUnit    = obj.value("ui_pixels_per_unit", 512.0f);
            s.canvasBackground = obj.value("ui_canvas_background", false);
            if (s.pixelsPerUnit < 1.0f)
                s.pixelsPerUnit = 1.0f;
            g_objectUiSettings[result->getUuid()] = s;
        }
    }

    // Restore the editor-side .particle asset link carried by this object. The
    // inline particle descriptors are re-synced from the asset file so edits
    // saved in the Particle Editor are reflected even after a reload.
    if (result && obj.contains("particle_asset") && obj["particle_asset"].is_string())
    {
        kString particleUuid = obj["particle_asset"].get<std::string>();
        if (!particleUuid.empty())
            g_objectParticleAssets[result->getUuid()] = particleUuid;
    }

    return result;
}

// ---------------------------------------------------------------------------
// Incremental (non-blocking) world loading
// ---------------------------------------------------------------------------
//
// Loading a large .world used to run start-to-finish inside a single call,
// freezing the editor until every object, material and terrain tile had been
// rebuilt. The load is now driven by a small state machine that the main loop
// pumps once per frame with a time budget, so the UI keeps rendering a progress
// overlay while the scene streams in. File parsing happens on a worker thread
// (pure CPU, no GL); every step that touches the scene graph or GPU runs on the
// main thread with the world driver current.

void Manager::requestLoadWorld(const kString &path)
{
    if (!projectOpened || !world)
        return;

    // Refuse a second request while one is running rather than tearing down a
    // half-built scene. The user can retry once the current load finishes.
    if (worldLoading)
    {
        std::cerr << "requestLoadWorld: a world load is already in progress\n";
        return;
    }

    // Stop any background lighting bake: its snapshot references the old
    // scene objects that the load is about to replace.
    cancelLightingBakeAndWait();

    fs::path loadPath = path;
    if (!fs::exists(loadPath))
    {
        std::cerr << "loadWorld: file not found: " << path << "\n";
        return;
    }

    // Reset all per-load state.
    worldLoading = true;
    worldLoadPhase = 1;
    worldLoadProgress = 0.0f;
    worldLoadStatus = "Reading world file...";
    worldLoadPath = loadPath;
    worldLoadData = json();
    worldLoadParseError.clear();
    worldLoadParseDone.store(false);
    worldLoadOldScenes.clear();
    worldLoadScenes.clear();
    worldLoadTerrainTiles.clear();
    worldLoadOldSceneIndex = 1;
    worldLoadSceneIndex = 0;
    worldLoadObjectIndex = 0;
    worldLoadTotalObjects = 0;
    worldLoadLoadedObjects = 0;
    worldLoadTileIndex = 0;
    worldLoadPopupOpened = false;

    // Parse the (potentially large) JSON on a worker thread. Parsing is pure CPU
    // work and never touches GL; the main thread joins it once it is done.
    if (worldLoadParseThread.joinable())
        worldLoadParseThread.join();
    worldLoadParseThread = std::thread([this, loadPath]() {
        json data;
        std::string err;
        try
        {
            std::ifstream f(loadPath);
            if (!f.is_open())
                throw std::runtime_error("cannot open file");
            data = json::parse(f);
        }
        catch (const std::exception &e)
        {
            err = e.what();
        }
        std::lock_guard<std::mutex> lock(worldLoadParseMutex);
        worldLoadData = std::move(data);
        worldLoadParseError = err;
        worldLoadParseDone.store(true);
    });
}

void Manager::updateWorldLoading()
{
    if (!worldLoading)
        return;

    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    const auto overBudget = [&start]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now() - start).count() >= 10;
    };

    while (worldLoading)
    {
        switch (worldLoadPhase)
        {
        case 1: // Parse (async) and start teardown of the previous world.
        {
            if (!worldLoadParseDone.load())
                return;
            if (worldLoadParseThread.joinable())
                worldLoadParseThread.join();

            if (!worldLoadParseError.empty())
            {
                std::cerr << "loadWorld: parse error: " << worldLoadParseError << "\n";
                worldLoading = false;
                worldLoadPhase = 0;
                return;
            }
            if (!worldLoadData.contains("scenes") || !worldLoadData["scenes"].is_array())
            {
                std::cerr << "loadWorld: no scenes array in file\n";
                worldLoading = false;
                worldLoadPhase = 0;
                return;
            }

            // Count objects for the progress bar.
            worldLoadTotalObjects = 0;
            for (const auto &sj : worldLoadData["scenes"])
                if (sj.contains("objects") && sj["objects"].is_array())
                    worldLoadTotalObjects += sj["objects"].size();

            // Stop a running game first: the Play snapshot and the physics/script
            // runtimes drive the very scene objects that are about to be deleted.
            if (panelGame && panelGame->getPlayState() != GamePlayState::Stopped)
                panelGame->pressStop();

            // Old baked nav meshes are keyed by now-stale object UUIDs — drop them.
            clearAllNavMeshes();
            stopAnimators();

            // Rebuilt from the world file below; drop stale Ingame UI (.ui) and
            // particle asset links.
            clearObjectUiAssets();
            clearObjectParticleAssets();

            // Unload the previous world's terrain BEFORE its scene is destroyed:
            // kTerrain owns the mesh it registered in that scene, so unloading
            // later (or deleting the mesh through the scene graph) is a double-free.
            if (terrainManager)
            {
                terrainManager->clear();
                delete terrainManager;
                terrainManager = nullptr;
            }

            // Remove non-editor cameras before deleting scene objects.
            {
                auto cams = world->getCameras();
                for (kCamera *c : cams)
                    if (c != editorCamera)
                        world->removeCamera(c);
            }

            // Snapshot the previous scenes (index 0 is the editor scene and is
            // kept). Their objects are deleted incrementally in phase 2 so a
            // large outgoing scene does not freeze the editor either.
            worldLoadOldScenes = world->getScenes();
            worldLoadOldSceneIndex = (worldLoadOldScenes.size() > 1) ? 1 : worldLoadOldScenes.size();
            defaultGameCamera = nullptr;
            selectedObject = nullptr;
            selectedScene = nullptr;
            selectedObjects.clear();

            worldLoadPhase = 2;
            worldLoadStatus = "Closing previous scene...";
            worldLoadProgress = 0.02f;
            break;
        }
        case 2: // Delete the previous game-scene objects, a few per frame.
        {
            bool finished = true;
            while (worldLoadOldSceneIndex < worldLoadOldScenes.size())
            {
                kScene *oldScene = worldLoadOldScenes[worldLoadOldSceneIndex];
                kObject *root = oldScene ? oldScene->getRootNode() : nullptr;
                std::vector<kObject *> children =
                    root ? root->getChildren() : std::vector<kObject *>();
                if (!children.empty() && children.front())
                {
                    kObject *child = children.front();
                    // detachFromParent() keeps the parent's child list free of
                    // dangling pointers while the deletion is spread over frames.
                    child->detachFromParent();
                    deleteObjectRecursive(child);
                    if (overBudget())
                    {
                        finished = false;
                        break;
                    }
                    continue;
                }
                ++worldLoadOldSceneIndex;
            }

            // The renderer's spatial index may still reference the objects we
            // just deleted; force it to rebuild before the next render pass.
            if (getRenderer())
                getRenderer()->setOctreeDirty();

            if (!finished)
            {
                // The hierarchy keeps raw pointers to the objects we just
                // deleted; rebuild its list before the panels draw this frame.
                if (panelHierarchy)
                    panelHierarchy->refreshList();
                return;
            }

            // Shells are now empty. Remove them and immediately create the new
            // (still empty) scenes in the same step, so the editor never observes
            // a null current scene while the rest of the world streams in.
            for (size_t i = 1; i < worldLoadOldScenes.size(); ++i)
            {
                kScene *oldScene = worldLoadOldScenes[i];
                if (!oldScene)
                    continue;
                if (oldScene->getRootNode())
                    delete oldScene->getRootNode();
                world->removeScene(oldScene);
                if (scene == oldScene)
                    scene = nullptr;
                delete oldScene;
            }
            worldLoadOldScenes.clear();
            worldLoadOldSceneIndex = 1;

            // Restore the physics layers stored in the world file (fall back to
            // the project's layer settings when the world predates layer support).
            if (worldLoadData.contains("physics_layers") && worldLoadData["physics_layers"].is_array())
            {
                std::vector<std::string> layers;
                for (const auto &l : worldLoadData["physics_layers"])
                    if (l.is_string())
                        layers.push_back(l.get<std::string>());
                if (!layers.empty())
                {
                    layerSettings.layers = layers;
                    saveLayerSettings();
                }
            }
            world->setPhysicsLayers(layerSettings.layers);

            // Create the new scenes with their per-scene settings.
            worldLoadStatus = "Creating scenes...";
            worldLoadProgress = 0.1f;

            kAssetManager *am = getAssetManager();
            worldLoadScenes.clear();
            kScene *lastScene = nullptr;
            for (const auto &sceneJson : worldLoadData["scenes"])
            {
                std::string sceneUuid = sceneJson.value("uuid", "");
                std::string sceneName = sceneJson.value("name", "Scene");
                bool sceneActive = sceneJson.value("active", true);

                kScene *newScene = world->createScene(sceneName, sceneUuid);
                if (!newScene)
                {
                    // Preserve index alignment with the JSON scene array.
                    worldLoadScenes.push_back(nullptr);
                    continue;
                }
                newScene->setActive(sceneActive);

                if (sceneJson.contains("ambient_light"))
                {
                    const auto &al = sceneJson["ambient_light"];
                    newScene->setAmbientLightColor(kVec3(al.value("r", 0.1f), al.value("g", 0.1f), al.value("b", 0.1f)));
                }
                newScene->setShadowsEnabled(sceneJson.value("shadows_enabled", true));
                newScene->setShadowBias(sceneJson.value("shadow_bias", 0.0f));
                newScene->setShadowNormalBias(sceneJson.value("shadow_normal_bias", 0.0003f));
                newScene->setShadowNormalOffset(sceneJson.value("shadow_normal_offset", 1.5f));
                newScene->setShadowMapResolution(sceneJson.value("shadow_map_resolution", 2048));
                newScene->setShadowSoftness(sceneJson.value("shadow_softness", 1.5f));
                newScene->setSkyboxAmbientEnabled(sceneJson.value("skybox_ambient_enabled", false));
                newScene->setSkyboxAmbientStrength(sceneJson.value("skybox_ambient_strength", 1.0f));

                // Ensure every loaded scene has the default skybox so the editor
                // view is never sky-less.
                if (newScene->getSkyboxMaterial() == nullptr)
                    applyDefaultSkybox(newScene);

                // Pre-initialise the terrain manager if the scene contains terrain
                // objects. This must happen BEFORE the object loop so that
                // loadObjectFromJson receives a non-null terrainMgr pointer and
                // can create kTerrain tiles through it.
                if (!terrainManager && sceneJson.contains("objects") && sceneJson["objects"].is_array())
                {
                    for (const auto &objJson : sceneJson["objects"])
                    {
                        if (objJson.value("type", "") == "terrain")
                        {
                            terrainManager = new kTerrainManager();
                            terrainManager->init(newScene, am,
                                                 objJson.value("worldSize", 256.0f),
                                                 objJson.value("heightRes", 513));
                            break;
                        }
                    }
                }

                worldLoadScenes.push_back(newScene);
                lastScene = newScene;
            }

            // Fallback: never leave the editor without a current scene.
            if (!lastScene)
            {
                lastScene = world->createScene("Scene");
                if (lastScene)
                    applyDefaultSkybox(lastScene);
            }
            if (lastScene)
                setScene(lastScene);
            if (panelHierarchy)
                panelHierarchy->refreshList();

            worldLoadSceneIndex = 0;
            worldLoadObjectIndex = 0;
            worldLoadPhase = 4;
            worldLoadStatus = "Loading objects...";
            worldLoadProgress = 0.15f;
            break;
        }
        case 4: // Instantiate scene objects with a per-frame time budget.
        {
            const auto &scenesJson = worldLoadData["scenes"];
            kAssetManager *am = getAssetManager();

            while (worldLoadSceneIndex < scenesJson.size())
            {
                const auto &sceneJson = scenesJson[worldLoadSceneIndex];
                kScene *target = (worldLoadSceneIndex < worldLoadScenes.size())
                                     ? worldLoadScenes[worldLoadSceneIndex]
                                     : nullptr;
                if (!sceneJson.contains("objects") || !sceneJson["objects"].is_array())
                {
                    ++worldLoadSceneIndex;
                    worldLoadObjectIndex = 0;
                    continue;
                }

                const auto &objects = sceneJson["objects"];
                while (worldLoadObjectIndex < objects.size())
                {
                    // A missing scene (createScene failure) has no target to add
                    // objects to; still advance so the load can complete.
                    if (target)
                        loadObjectFromJson(objects[worldLoadObjectIndex], target, world, am,
                                           projectPath, editorCamera, nullptr, terrainManager);
                    ++worldLoadObjectIndex;
                    ++worldLoadLoadedObjects;
                    if (worldLoadTotalObjects > 0)
                        worldLoadProgress = 0.15f + 0.65f *
                            ((float)worldLoadLoadedObjects / (float)worldLoadTotalObjects);
                    worldLoadStatus = "Loading objects... (" +
                                      std::to_string(worldLoadLoadedObjects) + " / " +
                                      std::to_string(worldLoadTotalObjects) + ")";
                    if (overBudget())
                        return;
                }
                ++worldLoadSceneIndex;
                worldLoadObjectIndex = 0;
            }

            // Objects were streamed in across many frames while the renderers
            // kept drawing, so their static octrees were rebuilt from a partial
            // scene. Invalidate them now that every object exists, otherwise
            // late-loaded static meshes stay outside the visibility set.
            dirtySceneOctrees();

            worldLoadSceneIndex = 0;
            worldLoadObjectIndex = 0;
            worldLoadPhase = 5;
            worldLoadStatus = "Applying materials...";
            worldLoadProgress = 0.8f;
            break;
        }
        case 5: // Re-apply stored materials, one top-level object at a time.
        {
            // Second pass: rebuild runtime materials from the per-object material
            // UUIDs restored during load. Done here (not in loadObjectFromJson)
            // because it needs fileMap to resolve a UUID to its .mat path.
            auto scenes = world->getScenes();
            while (worldLoadSceneIndex < scenes.size())
            {
                kScene *s = scenes[worldLoadSceneIndex];
                kObject *root = s ? s->getRootNode() : nullptr;
                std::vector<kObject *> children =
                    root ? root->getChildren() : std::vector<kObject *>();
                while (worldLoadObjectIndex < children.size())
                {
                    reapplyMaterialsRecursive(this, children[worldLoadObjectIndex], projectPath);
                    ++worldLoadObjectIndex;
                    if (worldLoadTotalObjects > 0)
                        worldLoadProgress = 0.8f + 0.05f *
                            ((float)worldLoadLoadedObjects / (float)worldLoadTotalObjects);
                    if (overBudget())
                        return;
                }
                ++worldLoadSceneIndex;
                worldLoadObjectIndex = 0;
            }

            // The prefab editor renders its own isolated world; rebuild that
            // world's materials too. Its shaders/textures belong to the prefab
            // driver's context, so make that driver current for the rebuild.
            if (prefabEditing && prefabWorld)
            {
                kDriver *savedDriver = kDriver::getCurrent();
                if (prefabRenderer && prefabRenderer->getDriver())
                {
                    prefabRenderer->getDriver()->makeCurrent(window);
                    kDriver::setCurrent(prefabRenderer->getDriver());
                }
                reapplyStoredMaterialsInWorld(prefabWorld);
                if (savedDriver)
                {
                    savedDriver->makeCurrent(window);
                    kDriver::setCurrent(savedDriver);
                }
            }

            worldLoadSceneIndex = 0;
            worldLoadObjectIndex = 0;
            worldLoadPhase = 6;
            worldLoadStatus = "Restoring view...";
            worldLoadProgress = 0.87f;
            break;
        }
        case 6: // Restore the editor camera pose, then prepare terrain passes.
        {
            if (editorCamera && worldLoadData.contains("editor_camera") &&
                worldLoadData["editor_camera"].is_object())
            {
                const json &ec = worldLoadData["editor_camera"];
                if (ec.contains("position"))
                {
                    const auto &p = ec["position"];
                    editorCamera->setPosition(kVec3(p.value("x", 0.0f), p.value("y", 0.0f), p.value("z", 0.0f)));
                }
                if (ec.contains("rotation"))
                {
                    const auto &r = ec["rotation"];
                    // glm::quat ctor is (w, x, y, z).
                    editorCamera->setRotation(kQuat(
                        r.value("w", 1.0f), r.value("x", 0.0f), r.value("y", 0.0f), r.value("z", 0.0f)));
                }
                if (ec.contains("orbit_pivot"))
                {
                    const auto &op = ec["orbit_pivot"];
                    editorCamOrbitPivot = kVec3(op.value("x", 0.0f), op.value("y", 0.0f), op.value("z", 0.0f));
                }
                editorCamOrbitDistance = ec.value("orbit_distance", editorCamOrbitDistance);
                if (ec.contains("fov"))
                    editorCamera->setFOV(ec.value("fov", 60.0f));
                if (ec.contains("near_clip"))
                    editorCamera->setNearClip(ec.value("near_clip", 0.1f));
                if (ec.contains("far_clip"))
                    editorCamera->setFarClip(ec.value("far_clip", 10000.0f));
                editorCamLoadPending = true;
            }

            // Restore the Game panel's active camera. The camera's serialized
            // near/far clip distances and FOV were loaded with its object; this
            // makes the Game panel use that camera again after the reload.
            defaultGameCamera = nullptr;
            if (worldLoadData.contains("active_camera") && worldLoadData["active_camera"].is_string())
            {
                const kString camUuid = worldLoadData["active_camera"].get<std::string>();
                if (!camUuid.empty() && world)
                {
                    for (kCamera *cam : world->getCameras())
                    {
                        if (cam && cam != editorCamera && cam->getUuid() == camUuid)
                        {
                            defaultGameCamera = cam;
                            break;
                        }
                    }
                }
            }

            worldLoadStatus = "Loading terrain data...";
            worldLoadProgress = 0.9f;
            worldLoadTerrainTiles.clear();
            worldLoadTileIndex = 0;

            if (!terrainManager || !projectOpened)
            {
                worldLoadPhase = 9;
                break;
            }

            // Foliage layer definitions are terrain-wide, so they are read once
            // here rather than per tile.
            if (panelTerrain)
                panelTerrain->loadFoliageLayers(projectPath / "Library" / "Terrains");

            for (const auto &pair : terrainManager->getTiles())
                worldLoadTerrainTiles.push_back(pair.second.get());

            worldLoadPhase = 7;
            break;
        }
        case 7: // Terrain pass 1 — read every tile payload before building.
        {
            // Reading all payloads before any mesh is built matters: stitching
            // averages each shared edge with its neighbour, so interleaving
            // load/rebuild made tiles stitch against neighbours that still held
            // construction-time zeros, leaving seams.
            fs::path libDir = projectPath / "Library" / "Terrains";
            while (worldLoadTileIndex < worldLoadTerrainTiles.size())
            {
                kTerrain *tile = worldLoadTerrainTiles[worldLoadTileIndex++];
                if (!tile || !tile->getMesh())
                    continue;

                kString uuid = tile->getMesh()->getUuid();
                kString hFile = libDir.string() + "/" + uuid + ".height";
                kString sFile = libDir.string() + "/" + uuid + ".splat";
                if (fs::exists(hFile))
                    tile->loadHeightData(hFile);
                if (fs::exists(sFile))
                    tile->loadSplatMap(sFile);

                if (worldLoadTerrainTiles.size() > 0)
                    worldLoadProgress = 0.9f + 0.05f *
                        ((float)worldLoadTileIndex / (float)worldLoadTerrainTiles.size());
                if (overBudget())
                    return;
            }
            worldLoadTileIndex = 0;
            worldLoadPhase = 8;
            worldLoadStatus = "Building terrain...";
            break;
        }
        case 8: // Terrain pass 2 — build the GPU meshes.
        {
            while (worldLoadTileIndex < worldLoadTerrainTiles.size())
            {
                kTerrain *tile = worldLoadTerrainTiles[worldLoadTileIndex++];
                if (tile && tile->getMesh())
                    tile->reload(true);

                worldLoadProgress = 0.95f + 0.05f *
                    ((float)worldLoadTileIndex / (float)worldLoadTerrainTiles.size());
                if (overBudget())
                    return;
            }
            if (getRenderer())
                getRenderer()->setOctreeDirty();
            worldLoadPhase = 9;
            break;
        }
        case 9: // Finish.
        {
            worldName = worldLoadPath.stem().string();
            worldPath = worldLoadPath;

            // Final safety net: some load paths (e.g. worlds with no terrain)
            // skip the terrain build phase that normally dirties the octrees.
            // Rebuild every renderer's spatial index against the complete scene
            // so all static meshes are visible immediately after loading.
            dirtySceneOctrees();

            // Re-attach baked lighting from the project's lighting cache. This
            // happens after imported sub-mesh UUIDs have been regenerated, so
            // the root-UUID + hierarchy-path keys can resolve them correctly.
            loadLightingCache();
            applyLightingCacheToScene();
            refreshLightingCacheInfo();

            projectSaved = true;
            refreshWindowTitle();

            if (panelHierarchy)
                panelHierarchy->refreshList();

            std::cout << "World loaded: " << worldLoadPath << "\n";

            worldLoadProgress = 1.0f;
            worldLoading = false;
            worldLoadPhase = 0;
            worldLoadData = json();
            worldLoadScenes.clear();
            worldLoadTerrainTiles.clear();
            return;
        }
        default:
            worldLoading = false;
            worldLoadPhase = 0;
            return;
        }
    }
}

void Manager::loadWorld(const kString &path)
{
    // Synchronous compatibility entry point: queue the load, then pump the
    // state machine to completion. Interactive callers use requestLoadWorld()
    // so the main loop can render the progress overlay while the work runs.
    requestLoadWorld(path);
    while (worldLoading)
    {
        updateWorldLoading();
        // The first phase waits on the parse worker; yield so it can finish.
        if (worldLoading && worldLoadPhase == 1)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void Manager::drawWorldLoadingOverlay()
{
    if (worldLoading && !worldLoadPopupOpened)
    {
        ImGui::OpenPopup("Loading World##kemena_worldload");
        worldLoadPopupOpened = true;
    }
    if (!worldLoadPopupOpened)
        return;

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_Appearing);

    if (ImGui::BeginPopupModal("Loading World##kemena_worldload", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        if (worldLoading)
        {
            ImGui::TextUnformatted(worldLoadStatus.c_str());

            float p = worldLoadProgress;
            if (p < 0.0f) p = 0.0f;
            if (p > 1.0f) p = 1.0f;
            ImGui::ProgressBar(p, ImVec2(380.0f, 0.0f));

            ImGui::Spacing();
            ImGui::TextDisabled("%s", worldLoadPath.filename().string().c_str());
        }
        else
        {
            ImGui::CloseCurrentPopup();
            worldLoadPopupOpened = false;
        }
        ImGui::EndPopup();
    }
    else
    {
        worldLoadPopupOpened = false;
    }
}

void Manager::loadDefaultWorkspace()
{
    if (!gui)
        return;

    HRSRC hRes = FindResource(NULL, "LAYOUT_DEFAULT", RT_RCDATA);
    if (!hRes)
        return;

    HGLOBAL hData = LoadResource(NULL, hRes);
    DWORD size = SizeofResource(NULL, hRes);
    const char *data = static_cast<const char *>(LockResource(hData));
    if (data && size > 0)
        gui->loadIniSettingsFromMemory(data, size);
}

void Manager::loadProjectWorkspace()
{
    if (!gui)
        return;

    // Loading an ImGui layout must be deferred to the start of the next frame
    // (mirrors MainMenu's workspace Load action). The menu action that opens a
    // project runs mid-frame, after ImGui has already begun building the UI.
    fs::path workspacePath = projectPath / savedWorkspaceFileName;
    if (fs::exists(workspacePath))
    {
        layoutFileName = workspacePath.string();
        isReloadLayout = true;
        isReloadDefaultLayout = false;
    }
    else
    {
        isReloadDefaultLayout = true;
        isReloadLayout = false;
    }
}

// ---------------------------------------------------------------------------
// Open graph-editor file persistence (workspace.ini [OpenFiles] section)
// ---------------------------------------------------------------------------

void Manager::saveOpenEditorFiles(const fs::path &workspacePath)
{
    if (!projectOpened)
        return;

    // Collect the file loaded in each graph editor panel, but only when that
    // panel is currently visible (matching the user's "panel is opened" rule).
    std::string logicGraphFile, animatorFile, shaderGraphFile, animationFile, guiFile;
    if (showPanel.scriptEditor && panelLogicGraph)
        logicGraphFile = panelLogicGraph->getFilePath();
    if (showPanel.animatorEditor && panelAnimator)
        animatorFile = panelAnimator->getFilePath();
    if (showPanel.shaderEditor && panelShaderGraph)
        shaderGraphFile = panelShaderGraph->getFilePath();
    if (showPanel.animationEditor && panelAnimation)
        animationFile = panelAnimation->getFilePath();
    if (showPanel.guiEditor && panelGui)
        guiFile = panelGui->getFilePath();

    // The prefab editor is a dedicated sub-editor: remember which .prefab was
    // open so reopening the project also restores the Prefab panel (the panel
    // is auto-hidden unless a prefab is being edited, so its visibility alone
    // is not enough to bring it back).
    std::string prefabFile;
    if (prefabEditing && !editingPrefabPath.empty())
        prefabFile = editingPrefabPath.string();

    if (logicGraphFile.empty() && animatorFile.empty() &&
        shaderGraphFile.empty() && animationFile.empty() && guiFile.empty() &&
        prefabFile.empty())
        return;

    // Store paths relative to the project so the workspace stays portable.
    auto relPath = [&](const std::string &p) -> std::string
    {
        if (p.empty())
            return "";
        std::error_code ec;
        fs::path abs = fs::absolute(p, ec);
        if (ec || abs.empty())
            return p;
        fs::path rel = fs::relative(abs, projectPath, ec);
        return ec ? abs.generic_string() : rel.generic_string();
    };

    std::ofstream f(workspacePath, std::ios::app);
    if (!f.is_open())
        return;

    f << "\n[OpenFiles]\n";
    if (!logicGraphFile.empty())  f << "LogicGraphFile="  << relPath(logicGraphFile)  << "\n";
    if (!animatorFile.empty())    f << "AnimatorFile="    << relPath(animatorFile)    << "\n";
    if (!shaderGraphFile.empty()) f << "ShaderGraphFile=" << relPath(shaderGraphFile) << "\n";
    if (!animationFile.empty())   f << "CinematicFile="   << relPath(animationFile)   << "\n";
    if (!guiFile.empty())         f << "GuiFile="         << relPath(guiFile)         << "\n";
    if (!prefabFile.empty())      f << "PrefabFile="      << relPath(prefabFile)      << "\n";
    f << "\n";
    f.close();
}

void Manager::restoreOpenEditorFiles(const fs::path &workspacePath)
{
    if (!projectOpened)
        return;

    std::ifstream f(workspacePath);
    if (!f.is_open())
        return;

    std::string logicGraphFile, animatorFile, shaderGraphFile, animationFile, guiFile;
    std::string prefabFile;
    bool inOpenFiles = false;
    std::string line;
    while (std::getline(f, line))
    {
        // Strip surrounding whitespace.
        size_t b = line.find_first_not_of(" \t\r");
        size_t e = line.find_last_not_of(" \t\r");
        if (b == std::string::npos)
            continue;
        line = line.substr(b, e - b + 1);

        if (line.size() >= 2 && line.front() == '[' && line.back() == ']')
        {
            inOpenFiles = (line == "[OpenFiles]");
            continue;
        }
        if (!inOpenFiles)
            continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (val.empty())
            continue;

        if      (key == "LogicGraphFile")  logicGraphFile  = val;
        else if (key == "AnimatorFile")    animatorFile    = val;
        else if (key == "ShaderGraphFile") shaderGraphFile = val;
        else if (key == "CinematicFile")   animationFile   = val;
        else if (key == "GuiFile")         guiFile         = val;
        else if (key == "PrefabFile")      prefabFile      = val;
    }
    f.close();

    // Resolve stored (possibly relative) paths against the project directory.
    auto resolvePath = [&](const std::string &p) -> fs::path
    {
        fs::path cand(p);
        if (cand.is_absolute())
            return cand;
        return projectPath / p;
    };

    // Re-open each saved file through the same route a project-panel
    // double-click uses (shows the panel, loads the file, sets editor mode).
    if (panelProject && panelProject->onFileDoubleClicked)
    {
        if (!logicGraphFile.empty())
        {
            fs::path p = resolvePath(logicGraphFile);
            if (fs::exists(p))
                panelProject->onFileDoubleClicked(p.string());
        }
        if (!shaderGraphFile.empty())
        {
            fs::path p = resolvePath(shaderGraphFile);
            if (fs::exists(p))
                panelProject->onFileDoubleClicked(p.string());
        }
        if (!animatorFile.empty())
        {
            fs::path p = resolvePath(animatorFile);
            if (fs::exists(p))
                panelProject->onFileDoubleClicked(p.string());
        }
        if (!animationFile.empty())
        {
            fs::path p = resolvePath(animationFile);
            if (fs::exists(p))
                panelProject->onFileDoubleClicked(p.string());
        }
        if (!guiFile.empty())
        {
            fs::path p = resolvePath(guiFile);
            if (fs::exists(p))
                panelProject->onFileDoubleClicked(p.string());
        }
        // Re-open the prefab editor last: this recreates the Prefab panel and
        // sets prefabEditing, which the panel's auto-show logic keys off.
        if (!prefabFile.empty())
        {
            fs::path p = resolvePath(prefabFile);
            if (fs::exists(p))
                panelProject->onFileDoubleClicked(p.string());
        }
    }

    // Restoring the workspace re-opens editor files but must not steal focus
    // from the default layout, so drop any focus request the open calls queued.
    pendingFocusWindow.clear();
}

void Manager::loadDefaultWorldInto(kScene *target)
{
    if (!target || !world)
        return;

    HRSRC hRes = FindResource(NULL, "WORLD_DEFAULT", RT_RCDATA);
    if (!hRes)
    {
        std::cerr << "loadDefaultWorldInto: WORLD_DEFAULT resource not found\n";
        return;
    }
    HGLOBAL hData = LoadResource(NULL, hRes);
    DWORD size = SizeofResource(NULL, hRes);
    const char *bytes = static_cast<const char *>(LockResource(hData));
    if (!bytes || size == 0)
    {
        std::cerr << "loadDefaultWorldInto: WORLD_DEFAULT resource is empty\n";
        return;
    }

    json data;
    try
    {
        data = json::parse(bytes, bytes + size);
    }
    catch (const std::exception &e)
    {
        std::cerr << "loadDefaultWorldInto: parse error: " << e.what() << "\n";
        return;
    }

    if (!data.contains("scenes") || !data["scenes"].is_array() || data["scenes"].empty())
    {
        std::cerr << "loadDefaultWorldInto: no scenes in WORLD_DEFAULT\n";
        return;
    }

    // We only consume the first scene — the default world is intentionally
    // a single-scene placeholder; additional scenes would need their own
    // kScene allocation, which is outside this helper's contract.
    const auto &sceneJson = data["scenes"][0];

    if (sceneJson.contains("ambient_light"))
    {
        const auto &al = sceneJson["ambient_light"];
        target->setAmbientLightColor(kVec3(al.value("r", 0.1f),
                                           al.value("g", 0.1f),
                                           al.value("b", 0.1f)));
    }
    target->setShadowsEnabled(sceneJson.value("shadows_enabled", true));
    target->setShadowBias(sceneJson.value("shadow_bias", 0.0f));
    target->setShadowNormalBias(sceneJson.value("shadow_normal_bias", 0.0003f));
    target->setShadowNormalOffset(sceneJson.value("shadow_normal_offset", 1.5f));
    target->setShadowMapResolution(sceneJson.value("shadow_map_resolution", 2048));
    target->setShadowSoftness(sceneJson.value("shadow_softness", 1.5f));
    target->setSkyboxAmbientEnabled(sceneJson.value("skybox_ambient_enabled", false));
    target->setSkyboxAmbientStrength(sceneJson.value("skybox_ambient_strength", 1.0f));

    if (sceneJson.contains("objects") && sceneJson["objects"].is_array())
    {
        kAssetManager *am = getAssetManager();
        for (const auto &objJson : sceneJson["objects"])
            loadObjectFromJson(objJson, target, world, am, projectPath, editorCamera);
    }
}

// ---------------------------------------------------------------------------
// Prefabs
// ---------------------------------------------------------------------------

// Forward declaration so prefab functions can push InstantiateCommands.
// Definition lives in the drag-and-drop helpers section further below.
static void pushInstantiateCommand(Manager *mgr, kObject *root);

bool Manager::saveSelectedAsPrefab(const kString &prefabName)
{
    if (!projectOpened || !selectedObject)
    {
        std::cerr << "saveSelectedAsPrefab: no project or no selection\n";
        return false;
    }

    // Serialize the selected object subtree (kObject::serialize already recurses
    // into children, so the full tree is captured).
    json rootJson = selectedObject->serialize();

    kPrefab prefab;
    prefab.setUuid(generateUuid());
    prefab.setName(prefabName);
    prefab.setRootJson(rootJson);

    // Place the .prefab into the currently-browsed project folder, picking a
    // unique filename if one already exists.
    fs::path dir = getCurrentDirPath();
    fs::path filePath = dir / (prefabName + ".prefab");
    int counter = 1;
    while (fs::exists(filePath))
    {
        filePath = dir / (prefabName + " " + std::to_string(counter) + ".prefab");
        counter++;
    }

    if (!prefab.saveToFile(filePath.string()))
        return false;

    checkAssetChange();
    if (panelProject != nullptr)
    {
        panelProject->triggerRefresh();
        panelProject->pendingSelectUuid = prefab.getUuid();
    }
    return true;
}

kObject *Manager::instantiatePrefabInScene(const fs::path &prefabPath)
{
    if (!projectOpened || !scene)
        return nullptr;

    kPrefab prefab;
    if (!prefab.loadFromFile(prefabPath.string()))
        return nullptr;

    // Generate fresh per-node UUIDs while preserving template UUIDs so the
    // editor can match instance nodes back to the prefab template later.
    json instanceJson = kPrefab::instantiateJson(prefab.getRootJson());

    kAssetManager *am = getAssetManager();
    kObject *root = loadObjectFromJson(instanceJson, scene, world, am,
                                       projectPath, editorCamera, nullptr);
    if (!root)
        return nullptr;

    // Tag the instance root with the source prefab UUID. Each instance node
    // already has its own template_uuid set by instantiateJson + the recursive
    // loader, but the prefab_ref only belongs on the root.
    root->setPrefabRef(prefab.getUuid());

    if (panelHierarchy)
        panelHierarchy->refreshList();

    selectedObject = root;
    selectObject(root->getUuid(), true);
    projectSaved = false;
    refreshWindowTitle();

    pushInstantiateCommand(this, root);
    return root;
}

kObject *Manager::spawnPrefabInstanceAt(const fs::path &prefabPath,
                                        const kVec3 &position,
                                        const kQuat &rotation,
                                        const kVec3 &scale)
{
    if (!projectOpened || !scene || prefabPath.empty())
        return nullptr;

    // Foliage painting spawns many instances of the same prefab in one stroke,
    // so the parsed template is cached per file instead of being re-read for
    // every instance.
    const kString cacheKey = prefabPath.string();
    auto it = foliagePrefabCache.find(cacheKey);
    if (it == foliagePrefabCache.end())
    {
        kPrefab prefab;
        if (!prefab.loadFromFile(cacheKey))
            return nullptr;

        FoliagePrefabTemplate tmpl;
        tmpl.uuid = prefab.getUuid();
        tmpl.root = prefab.getRootJson();
        it = foliagePrefabCache.emplace(cacheKey, std::move(tmpl)).first;
    }

    // Fresh per-node UUIDs, template UUIDs preserved (same as a normal spawn).
    json instanceJson = kPrefab::instantiateJson(it->second.root);

    kAssetManager *am = getAssetManager();
    kObject *root = loadObjectFromJson(instanceJson, scene, world, am,
                                       projectPath, editorCamera, nullptr);
    if (!root)
        return nullptr;

    if (!it->second.uuid.empty())
        root->setPrefabRef(it->second.uuid);

    // Force-setters: the prefab's serialised transform must be replaced, and a
    // node flagged static by the prefab must still accept the placement.
    root->setPositionForced(position);
    root->setRotationForced(rotation);
    root->setScaleForced(scale);

    // The caller batches the stroke, so the selection / Hierarchy / undo entry
    // and window-title refresh are deliberately left to it.
    projectSaved = false;
    return root;
}

// Recursively drops nodes that have no visible geometry (lights, cameras,
// particles, decals, terrain) so an embedded prefab preview only contains
// renderable meshes/objects. This keeps the preview scene free of scene lights
// that would otherwise disturb the preview's own lighting (and keeps teardown
// to a simple deleteObjectRecursive without stale light/camera entries).
static json filterPrefabVisualNodes(const json &node)
{
    if (!node.is_object())
        return node;

    const std::string type = node.value("type", "object");
    if (type == "camera" || type == "light" || type == "particle" ||
        type == "terrain" || type == "decal" || type == "audio_listener" ||
        type == "audio_source")
        return json(); // dropped

    json out = node;
    if (node.contains("children") && node["children"].is_array())
    {
        json kids = json::array();
        for (const auto &c : node["children"])
        {
            json fc = filterPrefabVisualNodes(c);
            if (!fc.is_null())
                kids.push_back(fc);
        }
        out["children"] = kids;
    }
    return out;
}

kObject *Manager::loadPrefabPreview(const fs::path &prefabPath, kScene *targetScene, kWorld *targetWorld)
{
    if (!targetScene || !targetWorld || !projectOpened ||
        prefabPath.empty() || !fs::exists(prefabPath))
        return nullptr;

    kPrefab prefab;
    if (!prefab.loadFromFile(prefabPath.string()))
        return nullptr;

    kAssetManager *am = getAssetManager();
    if (!am)
        return nullptr;

    // Fresh per-node UUIDs so the preview instance never collides with a live one.
    json instanceJson = kPrefab::instantiateJson(prefab.getRootJson());
    json visualJson = filterPrefabVisualNodes(instanceJson);
    if (visualJson.is_null() || visualJson.empty())
        return nullptr;

    kObject *root = loadObjectFromJson(visualJson, targetScene, targetWorld, am,
                                       projectPath, editorCamera, nullptr, nullptr);
    if (!root)
        return nullptr;

    // loadObjectFromJson only restores the *references* (each node's material
    // UUID and the per-sub-mesh "submesh_materials" UUIDs) and leaves every mesh
    // on the flat default material. Rebuild the assigned runtime .mat materials
    // (mesh-level and per-sub-mesh) so the preview reflects the prefab's whole
    // visual setup — its real materials and sub-mesh material assignments —
    // rather than a single default-shaded mesh.
    //
    // applyMaterialToObject marks the project dirty (projectSaved = false +
    // refreshWindowTitle), which is wrong for a read-only preview, so snapshot
    // and restore that flag around the rebuild.
    const bool wasSaved = projectSaved;
    reapplyStoredMaterialsInWorld(targetWorld);
    projectSaved = wasSaved;
    refreshWindowTitle();

    return root;
}

// Reads the optional top-level "settings" object from a .prefab file. The
// template itself is loaded through kPrefab (which ignores this field), so the
// editor reads it separately and kPrefab's {type,uuid,name,root} format stays
// untouched.
static bool readPrefabSettingsJson(const fs::path &path, nlohmann::json &out)
{
    std::ifstream f(path);
    if (!f.is_open())
        return false;
    try
    {
        nlohmann::json data = nlohmann::json::parse(f);
        if (data.contains("settings") && data["settings"].is_object())
        {
            out = data["settings"];
            return true;
        }
    }
    catch (const std::exception &)
    {
        // Malformed file — caller falls back to defaults.
    }
    return false;
}

void Manager::editPrefab(const fs::path &prefabPath)
{
    if (!projectOpened)
        return;

    // If we're already editing a different prefab, save & close it first.
    if (prefabEditing)
        closePrefabEditor(true);

    if (!editingPrefab.loadFromFile(prefabPath.string()))
    {
        std::cerr << "editPrefab: failed to load " << prefabPath << "\n";
        return;
    }

    editingPrefabPath = prefabPath;

    // --- Create the prefab's own isolated world with its own asset manager ---
    // The prefab editor uses a completely separate rendering pipeline — its own
    // kWorld, kScene, kCamera, and kRenderer — so it never touches the game
    // world's scene graph or FBO.
    if (!prefabAssetManager)
    {
        prefabAssetManager = createAssetManager();
    }
    if (!prefabWorld)
    {
        prefabWorld = createWorld(prefabAssetManager);
    }

    // Build an isolated scene for the prefab editor (visible in hierarchy).
    prefabScene = prefabWorld->createScene("Prefab");

    // Load the prefab subtree with template UUIDs preserved (no instantiateJson)
    // so saving round-trips cleanly back to the same node identities.
    //
    // IMPORTANT: VAOs are not shared between GL contexts, so we must switch to
    // the prefab driver before loading any meshes.  The meshes' GPU resources
    // will then live in the prefab driver's context where they can be rendered.
    kDriver *savedDriver = kDriver::getCurrent();
    if (prefabRenderer && prefabRenderer->getDriver())
    {
        prefabRenderer->getDriver()->makeCurrent(window);
        kDriver::setCurrent(prefabRenderer->getDriver());
    }

    kAssetManager *am = getAssetManager();
    prefabRoot = loadObjectFromJson(editingPrefab.getRootJson(),
                                    prefabScene, prefabWorld, am,
                                    projectPath, editorCamera, nullptr);

    // Apply skybox — its cube mesh VAO, shader and cubemap must all live in the
    // prefab context, so build it with the prefab asset manager/driver.
    applyDefaultSkyboxToPrefab();

    // Add a default sun light to the prefab scene so objects are lit.
    // Name starts with '_' so the hierarchy panel hides it.
    {
        kLight *sun = prefabScene->addSunLight(
            kVec3(0.0f, 5.0f, 0.0f),
            kVec3(-0.5f, -1.0f, -0.5f),
            kVec3(1.0f, 1.0f, 1.0f),
            kVec3(1.0f, 1.0f, 1.0f));
        sun->setName("_SunLight_");
        sun->setPower(1.5f);
        prefabSunLight = sun;
    }

    // Duplicate the editor grid scene for the prefab panel.
    if (!prefabEditorScene)
    {
        prefabEditorScene = prefabWorld->createScene("_EditorScene_");
        prefabEditorScene->setFrustumCullingEnabled(false);

        kMesh *gridMesh = kMeshGenerator::generatePlane();
        gridMesh->setPosition(kVec3(0.0f, -0.01f, 0.0f));
        prefabEditorScene->addMesh(gridMesh);

        kShader *gridShader = am->loadGlslFromResource("SHADER_GRID");
        kMaterial *gridMat = am->createMaterial(gridShader);
        gridMat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);
        gridMat->setSingleSided(false);
        gridMesh->setMaterial(gridMat);
    }

    // Rebuild the runtime materials for the prefab subtree now that the prefab
    // driver is current. Unlike a world load, the prefab scene lives in its own
    // kWorld, so reapplyStoredMaterials() — which only walks the game world —
    // never touched it. Without this every prefab mesh kept the default
    // material applied at load and its assigned .mat was never realized, which
    // is why materials did not render in the Prefab panel.
    reapplyStoredMaterialsInWorld(prefabWorld);

    // Restore the previously-current driver so the caller (ImGui / main loop)
    // continues to operate with the correct GL context.
    if (savedDriver)
    {
        savedDriver->makeCurrent(window);
        kDriver::setCurrent(savedDriver);
    }

    // Position an editor camera so the prefab is framed reasonably.
    prefabCamera = new kCamera(nullptr, kCameraType::CAMERA_TYPE_FREE);
    prefabCamera->setPosition(kVec3(-5, 3, 8));
    prefabCamera->setLookAt(kVec3(0, 1, 0));
    prefabCamera->setFOV(60.0f);
    prefabCamera->setName("__PrefabEditCamera__");
    prefabWorld->addCamera(prefabCamera, prefabCamera->getUuid());

    // Load any persisted prefab scene settings (lighting / sky / sky ambient /
    // preview camera) and apply them to the freshly-built prefab scene. Older
    // prefabs have no "settings" block, in which case the defaults are kept.
    prefabSceneSettings = PrefabSceneSettings();
    {
        nlohmann::json savedSettings;
        if (readPrefabSettingsJson(prefabPath, savedSettings))
            prefabSceneSettingsFromJson(savedSettings);
    }
    applyPrefabSceneSettings();

    // Baseline snapshots back the Apply/Revert dirty indicator. Capturing them
    // now guarantees the freshly-opened prefab starts out "clean".
    prefabBaselineRoot = prefabRoot ? prefabRoot->serialize() : nlohmann::json();
    prefabBaselineSettings = prefabSceneSettingsToJson();
    prefabEditorModified = false;

    prefabEditing = true;
    hierarchyShowsPrefab = true; // hierarchy now shows prefab scene graph
    // Make the Prefab viewport the sticky active context immediately, so the
    // Hierarchy/Inspector show the prefab on the very first frame rather than
    // waiting for the user to click the panel.
    lastFocusedPanel = FocusedPanel::Prefab;

    // No auto-selection — the user can click to select objects as needed.
    prefabSelectedObjects.clear();
    prefabSelectedObject = nullptr;

    if (panelHierarchy)
        panelHierarchy->refreshList();
}

void Manager::closePrefabEditor(bool saveChanges)
{
    if (!prefabEditing)
        return;

    bool savedSuccessfully = false;
    kString savedPrefabUuid;

    if (saveChanges && prefabRoot)
    {
        // Serialize the (possibly-edited) root subtree and write the .prefab
        // file together with the scene settings (lighting / sky / camera).
        // UUIDs are preserved because we never re-randomized them on load.
        savedSuccessfully = saveEditingPrefabFile();
        savedPrefabUuid = editingPrefab.getUuid();
    }

    // Tear down the editor scene. Children are owned by the scene-graph nodes,
    // so deleting children of the root recursively frees the prefab subtree.
    if (prefabScene)
    {
        if (prefabScene->getRootNode())
        {
            for (kObject *child : prefabScene->getRootNode()->getChildren())
                deleteObjectRecursive(child);
        }
        if (prefabWorld)
            prefabWorld->removeScene(prefabScene);
        delete prefabScene;
        prefabScene = nullptr;
    }

    if (prefabCamera && prefabWorld)
    {
        prefabWorld->removeCamera(prefabCamera);
        delete prefabCamera;
        prefabCamera = nullptr;
    }

    // Clean up the editor grid scene (duplicated for prefab panel).
    if (prefabEditorScene && prefabWorld)
    {
        prefabWorld->removeScene(prefabEditorScene);
        delete prefabEditorScene;
        prefabEditorScene = nullptr;
    }

    // Destroy the prefab's isolated world and asset manager.
    if (prefabWorld)
    {
        delete prefabWorld;
        prefabWorld = nullptr;
    }
    if (prefabAssetManager)
    {
        delete prefabAssetManager;
        prefabAssetManager = nullptr;
    }

    prefabRoot = nullptr;
    prefabSunLight = nullptr; // owned + freed with the scene's graph above
    prefabEditing = false;
    hierarchyShowsPrefab = false; // hierarchy returns to game world scene graph
    // The Prefab viewport is gone; hand the active context back to the scene so
    // the Inspector does not keep showing prefab-specific content.
    lastFocusedPanel = FocusedPanel::Scene;

    // Clear prefab-specific selection so nothing leaks to the world panel.
    prefabSelectedObjects.clear();
    prefabSelectedObject = nullptr;

    editingPrefabPath.clear();

    selectedObjects.clear();
    selectedObject = nullptr;

    // Propagate template edits to live instances. Each instance's world
    // transform (offset, rotation, scale) is preserved by
    // refreshAllPrefabInstances; per-instance subtree edits are dropped, since
    // those are only kept until the user clicks "Apply to Prefab".
    if (savedSuccessfully && !savedPrefabUuid.empty())
    {
        clearPrefabTemplateCache();
        reloadOpenWorldForPrefab(savedPrefabUuid);
    }

    if (panelHierarchy)
        panelHierarchy->refreshList();
}

// ---------------------------------------------------------------------------
// Prefab editor scene settings (lighting / sky / sky ambient / preview camera)
// ---------------------------------------------------------------------------

nlohmann::json Manager::prefabSceneSettingsToJson() const
{
    const PrefabSceneSettings &s = prefabSceneSettings;
    return nlohmann::json{
        {"lighting", {
            {"sun_enabled", s.sunEnabled},
            {"sun_power", s.sunPower},
            {"sun_diffuse", {s.sunDiffuse.x, s.sunDiffuse.y, s.sunDiffuse.z}},
            {"sun_pitch", s.sunPitch},
            {"sun_yaw", s.sunYaw},
            {"ambient", {s.ambientColor.x, s.ambientColor.y, s.ambientColor.z}},
        }},
        {"sky", {
            {"skybox_enabled", s.skyboxEnabled},
        }},
        {"sky_ambient", {
            {"enabled", s.skyAmbientEnabled},
            {"strength", s.skyAmbientStrength},
        }},
        {"preview_camera", {
            {"fov", s.camFOV},
            {"near", s.camNearClip},
            {"far", s.camFarClip},
            {"orbit_distance", s.camOrbitDistance},
        }},
    };
}

void Manager::prefabSceneSettingsFromJson(const nlohmann::json &j)
{
    auto readVec3 = [](const nlohmann::json &v, kVec3 def) -> kVec3
    {
        if (v.is_array() && v.size() >= 3)
            return kVec3(v[0].get<float>(), v[1].get<float>(), v[2].get<float>());
        return def;
    };

    if (j.contains("lighting") && j["lighting"].is_object())
    {
        const auto &l = j["lighting"];
        prefabSceneSettings.sunEnabled = l.value("sun_enabled", prefabSceneSettings.sunEnabled);
        prefabSceneSettings.sunPower   = l.value("sun_power", prefabSceneSettings.sunPower);
        if (l.contains("sun_diffuse"))
            prefabSceneSettings.sunDiffuse = readVec3(l["sun_diffuse"], prefabSceneSettings.sunDiffuse);
        prefabSceneSettings.sunPitch = l.value("sun_pitch", prefabSceneSettings.sunPitch);
        prefabSceneSettings.sunYaw   = l.value("sun_yaw", prefabSceneSettings.sunYaw);
        if (l.contains("ambient"))
            prefabSceneSettings.ambientColor = readVec3(l["ambient"], prefabSceneSettings.ambientColor);
    }

    if (j.contains("sky") && j["sky"].is_object())
        prefabSceneSettings.skyboxEnabled = j["sky"].value("skybox_enabled", prefabSceneSettings.skyboxEnabled);

    if (j.contains("sky_ambient") && j["sky_ambient"].is_object())
    {
        prefabSceneSettings.skyAmbientEnabled  = j["sky_ambient"].value("enabled", prefabSceneSettings.skyAmbientEnabled);
        prefabSceneSettings.skyAmbientStrength = j["sky_ambient"].value("strength", prefabSceneSettings.skyAmbientStrength);
    }

    if (j.contains("preview_camera") && j["preview_camera"].is_object())
    {
        const auto &c = j["preview_camera"];
        prefabSceneSettings.camFOV           = c.value("fov", prefabSceneSettings.camFOV);
        prefabSceneSettings.camNearClip      = c.value("near", prefabSceneSettings.camNearClip);
        prefabSceneSettings.camFarClip       = c.value("far", prefabSceneSettings.camFarClip);
        prefabSceneSettings.camOrbitDistance = c.value("orbit_distance", prefabSceneSettings.camOrbitDistance);
    }
}

void Manager::applyPrefabSceneSettings()
{
    if (!prefabScene)
        return;

    PrefabSceneSettings &s = prefabSceneSettings;

    // --- Lighting ---------------------------------------------------------
    if (prefabSunLight)
    {
        prefabSunLight->setActive(s.sunEnabled);
        prefabSunLight->setPower(s.sunPower);
        prefabSunLight->setDiffuseColor(s.sunDiffuse);
        // The renderer derives a sun's direction from its world rotation
        // (see kRenderer), so drive the orientation, not just setDirection().
        prefabSunLight->setRotation(kVec3(s.sunPitch, s.sunYaw, 0.0f));
        float pr = glm::radians(s.sunPitch);
        float yr = glm::radians(s.sunYaw);
        kVec3 dir(std::cos(pr) * std::sin(yr), std::sin(pr), std::cos(pr) * std::cos(yr));
        if (glm::length(dir) > 0.0001f)
            prefabSunLight->setDirection(glm::normalize(dir));
    }
    prefabScene->setAmbientLightColor(s.ambientColor);

    // --- Sky --------------------------------------------------------------
    if (s.skyboxEnabled)
    {
        if (prefabScene->getSkyboxMaterial() == nullptr)
            applyDefaultSkyboxToPrefab();
    }
    else
    {
        prefabScene->setSkybox(nullptr, nullptr);
    }

    // --- Sky ambient ------------------------------------------------------
    prefabScene->setSkyboxAmbientEnabled(s.skyAmbientEnabled);
    prefabScene->setSkyboxAmbientStrength(s.skyAmbientStrength);

    // --- Preview camera ---------------------------------------------------
    if (prefabCamera)
    {
        prefabCamera->setFOV(s.camFOV);
        prefabCamera->setNearClip(s.camNearClip);
        prefabCamera->setFarClip(s.camFarClip);
    }
    prefabOrbitDistance = s.camOrbitDistance;
}

bool Manager::saveEditingPrefabFile()
{
    if (!prefabEditing || !prefabRoot || editingPrefabPath.empty())
        return false;

    // Capture the current subtree, then write the .prefab file with the scene
    // settings appended as an additive top-level "settings" block.
    editingPrefab.setRootJson(prefabRoot->serialize());

    nlohmann::json data = {
        {"type", "prefab"},
        {"uuid", editingPrefab.getUuid()},
        {"name", editingPrefab.getName()},
        {"root", editingPrefab.getRootJson()},
        {"settings", prefabSceneSettingsToJson()},
    };

    std::ofstream f(editingPrefabPath.string());
    if (!f.is_open())
    {
        std::cerr << "saveEditingPrefabFile: cannot open " << editingPrefabPath << "\n";
        return false;
    }
    f << data.dump(4);
    f.close();

    // The saved state becomes the new clean baseline for the Apply/Revert UI.
    prefabBaselineRoot = editingPrefab.getRootJson();
    prefabBaselineSettings = prefabSceneSettingsToJson();
    prefabEditorModified = false;
    return true;
}

bool Manager::computePrefabEditorModified()
{
    if (!prefabEditing || !prefabRoot)
        return false;

    // The preview camera's orbit distance is driven by mouse-wheel zoom, which
    // is transient viewport navigation rather than an edit to the prefab. Strip
    // it from both snapshots so zooming never flags the prefab as modified,
    // while every other real setting change still does.
    nlohmann::json currentSettings  = prefabSceneSettingsToJson();
    nlohmann::json baselineSettings = prefabBaselineSettings;
    if (currentSettings.contains("preview_camera") && currentSettings["preview_camera"].is_object())
        currentSettings["preview_camera"].erase("orbit_distance");
    if (baselineSettings.contains("preview_camera") && baselineSettings["preview_camera"].is_object())
        baselineSettings["preview_camera"].erase("orbit_distance");
    if (currentSettings != baselineSettings)
        return true;

    return prefabRoot->serialize() != prefabBaselineRoot;
}

void Manager::reloadOpenWorldForPrefab(const kString &prefabUuid)
{
    if (prefabUuid.empty() || !world)
        return;

    // Only touch the open world when it actually contains an instance of this
    // prefab; otherwise there is nothing to refresh.
    bool used = false;
    std::function<void(kObject *)> scan = [&](kObject *node)
    {
        if (!node || used)
            return;
        if (node->getPrefabRef() == prefabUuid)
        {
            used = true;
            return;
        }
        for (kObject *c : node->getChildren())
            scan(c);
    };
    for (kScene *s : world->getScenes())
    {
        if (!s || !s->getRootNode())
            continue;
        for (kObject *c : s->getRootNode()->getChildren())
            scan(c);
    }
    if (!used)
        return;

    // Re-expand every instance in the open world from the freshly saved
    // template, preserving each instance's transform and placement.
    refreshAllPrefabInstances(prefabUuid);
}

void Manager::applyPrefabEditorChanges()
{
    if (!prefabEditing || !prefabRoot)
        return;

    kString uuid = editingPrefab.getUuid();
    if (!saveEditingPrefabFile())
        return;

    // Force dirty checks against the new file, then refresh the open world.
    clearPrefabTemplateCache();
    reloadOpenWorldForPrefab(uuid);

    projectSaved = false;
    refreshWindowTitle();
    if (panelHierarchy)
        panelHierarchy->refreshList();
}

void Manager::revertPrefabEditorChanges()
{
    if (!prefabEditing)
        return;

    // Reload the prefab editor from the on-disk file, discarding unsaved edits.
    fs::path path = editingPrefabPath;
    closePrefabEditor(/*saveChanges*/ false);
    if (!path.empty())
        editPrefab(path);
}

// ---------------------------------------------------------------------------
// Physics simulation
// ---------------------------------------------------------------------------
//
// On Play we walk the active scene, build a Jolt body per kObject that has
// a physics descriptor, and attach it via kObject::attachPhysics. The body's
// initial transform is taken from the object's CURRENT world transform, not
// the descriptor's stored position — the descriptor's position field is
// effectively unused after creation since the editor authors transforms via
// kObject::setPosition / setRotation directly.
//
// On Stop we destroy every body and detach. The kObject's local transform is
// restored separately by PanelGame's snapshot mechanism.

// Builds a terrain HeightField collider's sample grid from the owning mesh,
// honouring the descriptor's requested resolution (shape.heightSampleCount).
// The editor's Play path hands the descriptor straight to Jolt (unlike kWorld,
// which rebuilds it), so the samples are generated here — and regenerated after
// a project load, where they are, by design, not serialised.
static void buildHeightFieldColliderSamples(kObject *node)
{
    if (!node || !node->getHasPhysicsDesc())
        return;
    if (node->getType() != NODE_TYPE_MESH)
        return;

    kPhysicsObjectDesc &desc = node->getPhysicsDesc();
    if (desc.shape.type != kPhysicsShapeType::HeightField)
        return;

    kMesh *m = static_cast<kMesh *>(node);
    std::vector<kVec3> verts = m->getVertices();
    const size_t n = verts.size();
    const int g = static_cast<int>(std::lround(std::sqrt(static_cast<double>(n))));
    if (g < 2 || static_cast<size_t>(g) * g != n)
        return;

    int target = desc.shape.heightSampleCount;
    if (target < 2 || target > 4096)
        target = g;

    desc.shape.heightSamples.resize(static_cast<size_t>(target) * target);
    for (int z = 0; z < target; ++z)
    {
        const float fz = (target > 1) ? (static_cast<float>(z) / (target - 1)) * (g - 1) : 0.0f;
        const int z0 = static_cast<int>(fz);
        const int z1 = (std::min)(z0 + 1, g - 1);
        const float tz = fz - static_cast<float>(z0);
        for (int x = 0; x < target; ++x)
        {
            const float fx = (target > 1) ? (static_cast<float>(x) / (target - 1)) * (g - 1) : 0.0f;
            const int x0 = static_cast<int>(fx);
            const int x1 = (std::min)(x0 + 1, g - 1);
            const float tx = fx - static_cast<float>(x0);

            const float h00 = verts[static_cast<size_t>(z0) * g + x0].y;
            const float h10 = verts[static_cast<size_t>(z0) * g + x1].y;
            const float h01 = verts[static_cast<size_t>(z1) * g + x0].y;
            const float h11 = verts[static_cast<size_t>(z1) * g + x1].y;
            const float h0 = h00 + (h10 - h00) * tx;
            const float h1 = h01 + (h11 - h01) * tx;
            desc.shape.heightSamples[static_cast<size_t>(z) * target + x] = h0 + (h1 - h0) * tz;
        }
    }
    desc.shape.heightSampleCount = target;

    float world = m->getTerrainWorldSize();
    if (world <= 0.0f)
        world = 256.0f;
    const float spacing = world / static_cast<float>(target - 1);
    desc.shape.heightScale = kVec3(spacing, 1.0f, spacing);
    desc.shape.offset = kVec3(-world * 0.5f, 0.0f, -world * 0.5f);
}

void Manager::startPhysicsSimulation()
{
    if (!scene)
        return;
    if (!physicsManager)
    {
        physicsManager = createPhysicsManager();
        if (!physicsManager)
        {
            std::cerr << "Physics: failed to create kPhysicsManager\n";
            return;
        }
    }
    // init() is idempotent — always run it so a previously created but
    // uninitialised manager can never silently swallow body/character creation.
    if (!physicsManager->init())
    {
        std::cerr << "Physics: failed to initialise kPhysicsManager\n";
        physicsManager = nullptr;
        return;
    }
    // Apply the project's named physics layers (same-layer-only collision).
    physicsManager->setLayerNames(layerSettings.layers);

    physicsBodies.clear();
    characterBodies.clear();

    std::function<void(kObject *)> walk = [&](kObject *node)
    {
        if (!node)
            return;
        if (node->getHasPhysicsDesc())
        {
            // Terrain HeightField colliders need their sample grid built up front.
            buildHeightFieldColliderSamples(node);
            kPhysicsObjectDesc desc = node->getPhysicsDesc();
            // Seed the body from the object's current world transform so it
            // appears where the editor placed it, not at the descriptor's
            // (default-zero) position. Compose the collider offset so the
            // collider sits at its authored offset from the object's pivot.
            kQuat worldRot = node->getGlobalRotation();
            desc.position = node->getGlobalPosition() + worldRot * desc.offsetPosition;
            desc.rotation = worldRot * desc.offsetRotation;
            kPhysicsObject *body = physicsManager->createObject(desc);
            if (body)
            {
                node->attachPhysics(body);
                physicsBodies.push_back(node);
            }
            else
            {
                std::cerr << "Physics: createObject failed for '" << node->getName() << "'\n";
            }
        }
        // A character controller is independent of the rigid-body descriptor.
        if (node->getHasCharacterDesc())
        {
            kCharacterControllerDesc cd = node->getCharacterDesc();
            cd.position = node->getGlobalPosition();
            cd.rotation = node->getGlobalRotation();
            kCharacterController *cc = physicsManager->createCharacter(cd);
            if (cc)
            {
                node->attachCharacter(cc);
                characterBodies.push_back(node);
            }
            else
            {
                std::cerr << "Physics: createCharacter failed for '" << node->getName() << "'\n";
            }
        }
        for (kObject *c : node->getChildren())
            walk(c);
    };
    walk(scene->getRootNode());
}

void Manager::stopPhysicsSimulation()
{
    if (!physicsManager)
        return;
    for (kObject *obj : physicsBodies)
    {
        if (kPhysicsObject *body = obj->getPhysicsObject())
        {
            obj->detachPhysics();
            physicsManager->destroyObject(body);
        }
    }
    physicsBodies.clear();

    for (kObject *obj : characterBodies)
    {
        if (kCharacterController *cc = obj->getCharacterController())
        {
            obj->detachCharacter();
            physicsManager->destroyCharacter(cc);
        }
    }
    characterBodies.clear();
}

void Manager::stepPhysics(float dt)
{
    if (!physicsManager || dt <= 0.0f)
        return;

    // Clamp a stalled frame so one huge delta cannot turn into an enormous
    // collision/solver step (the classic "hit an object, everything stalls").
    dt = (std::min)(dt, 1.0f / 30.0f);

    const auto t0 = std::chrono::steady_clock::now();
    physicsManager->update(dt);
    const auto t1 = std::chrono::steady_clock::now();
    physicsStepMs =
        std::chrono::duration<float, std::milli>(t1 - t0).count();
    physicsContactEvents = physicsManager->getContactEventCount();

    // Sync each body's transform back into the scene-graph node so the
    // renderer picks up the new positions on the next draw. Sleeping bodies do
    // not move, so skip them: this avoids re-writing the same transform (and
    // waking the editor's caches) every frame once a pile has settled.
    int awake = 0;
    for (kObject *obj : physicsBodies)
    {
        kPhysicsObject *body = obj->getPhysicsObject();
        if (body && body->isActive())
        {
            ++awake;
            obj->syncFromPhysics();
        }
    }
    physicsAwakeBodies = awake;

    // Characters update their ground state inside physicsManager->update();
    // copy their resolved position back into the scene node.
    for (kObject *obj : characterBodies)
        if (obj->getCharacterController())
            obj->syncFromCharacter();

    // Fire OnCollision*/OnTrigger* events captured during the step to the
    // world's running script instances (kWorld::dispatchPhysicsContactEvents).
    if (world)
        world->dispatchPhysicsContactEvents(physicsManager, physicsBodies, characterBodies);
}

// ---------------------------------------------------------------------------
// Scripting
//
// Each attached AngelScript source is compiled to bytecode under
// Library/Scripts/<scriptUuid>.kbc. A script asset is identified per distinct
// source file, so two objects sharing one .as file share one compiled module
// asset. Compilation is checksum-gated: an unchanged source is not rebuilt.
// ---------------------------------------------------------------------------

void Manager::buildScripts(bool logSummary)
{
    if (!world || !scene)
        return;
    kScriptManager *sm = world->getScriptManager();
    if (!sm)
        return;

    fs::path scriptsDir = projectPath / "Library" / "Scripts";
    std::error_code ec;
    fs::create_directories(scriptsDir, ec);

    std::map<kString, kString> fileToAsset; // source path -> script-asset UUID
    std::map<kString, bool> fileCompiled;   // script-asset UUID -> compile OK
    bool changedMeta = false;
    int found = 0, okCount = 0, failCount = 0;

    std::function<void(kObject *)> walk = [&](kObject *node)
    {
        if (!node)
            return;
        for (kScript &comp : node->getScripts())
        {
            if (comp.fileName.empty())
                continue;
            ++found;
            fs::path asPath(comp.fileName);

            // ── Auto-generate / refresh the .as from its source .logic ──────
            // When a .logic node graph is attached to an object, the script
            // fileName points to Library/GeneratedScripts/<uuid>.as. That file
            // is normally (re)written when the .logic is saved in the Script
            // Editor, but it can be missing or STALE — e.g. the .logic was
            // edited/saved outside the editor, or a failed save left the old
            // output behind. Recompile it here when there is no output or the
            // .logic source is newer than it, otherwise an old graph silently
            // runs and edits (new nodes/variables) appear to have no effect.
            {
                fs::path genDir = projectPath / "Library" / "GeneratedScripts";
                if (asPath.parent_path() == genDir)
                {
                    const bool     asExists = fs::exists(asPath);
                    std::error_code ecTime;
                    fs::file_time_type asTime{};
                    if (asExists)
                        asTime = fs::last_write_time(asPath, ecTime);

                    std::string uuid = asPath.stem().string();
                    fs::path assetsDir = projectPath / "Assets";
                    std::error_code ec2;
                    for (auto it = fs::recursive_directory_iterator(assetsDir, ec2);
                         it != fs::recursive_directory_iterator(); it.increment(ec2))
                    {
                        if (ec2)
                            break;
                        if (!it->is_regular_file() || it->path().extension() != ".logic")
                            continue;
                        try
                        {
                            std::ifstream f(it->path());
                            if (!f.is_open())
                                continue;
                            nlohmann::json j;
                            f >> j;
                            if (j.value("uuid", std::string()) != uuid)
                                continue;

                            std::error_code ecSrc;
                            fs::file_time_type srcTime = fs::last_write_time(it->path(), ecSrc);
                            const bool stale = !asExists || (!ecSrc && !ecTime && srcTime > asTime);
                            if (stale)
                            {
                                kScriptGraph graph;
                                graph.fromJson(j);
                                kScriptGraphResult res = kScriptGraphCompiler::compile(graph);
                                if (res.success)
                                {
                                    fs::create_directories(genDir, ec2);
                                    std::ofstream out(asPath);
                                    if (out.is_open())
                                    {
                                        out << res.code;
                                        out.close();
                                    }
                                }
                                else if (panelConsole)
                                {
                                    // Surface the failure instead of leaving the
                                    // previous generated script silently active.
                                    panelConsole->addLog(LogLevel::Error,
                                                         "[Logic] Compile error in '%s': %s",
                                                         it->path().filename().string().c_str(),
                                                         res.error.c_str());
                                }
                            }
                        }
                        catch (...) { }
                        break;
                    }
                }
            }

            if (!fs::exists(asPath))
            {
                ++failCount;
                std::cerr << "buildScripts: source missing: " << comp.fileName << "\n";
                if (panelConsole)
                    panelConsole->addLog(LogLevel::Error,
                                         "[Script] Source missing for '%s': %s",
                                         node->getName().c_str(), comp.fileName.c_str());
                continue;
            }

            // One script-asset UUID per distinct source file.
            auto fit = fileToAsset.find(comp.fileName);
            bool firstForFile = (fit == fileToAsset.end());
            kString sid = firstForFile
                              ? (comp.scriptUuid.empty() ? generateUuid() : comp.scriptUuid)
                              : fit->second;

            kString srcSum = generateFileChecksum(comp.fileName);
            fs::path bc = scriptsDir / (sid + ".kbc");

            if (firstForFile)
            {
                fileToAsset[comp.fileName] = sid;
                sm->registerScriptAsset(sid, comp.fileName);

                bool ok = true;
                if (comp.checksum != srcSum || !fs::exists(bc))
                {
                    ok = sm->compileToBytecode(sid, bc.string());
                    if (!ok)
                    {
                        std::cerr << "buildScripts: compile failed: " << comp.fileName << "\n";
                        if (panelConsole)
                            panelConsole->addLog(LogLevel::Error,
                                                 "[Script] Compile failed: %s", comp.fileName.c_str());
                    }
                }
                else
                {
                    sm->setBytecodePath(sid, bc.string());
                }
                fileCompiled[sid] = ok;
                if (ok)
                    ++okCount;
                else
                    ++failCount;
            }

            if (comp.scriptUuid != sid)
            {
                comp.scriptUuid = sid;
                changedMeta = true;
            }
            // Only record the checksum once the source actually compiled, so a
            // broken script is retried on the next build.
            if (fileCompiled[sid] && comp.checksum != srcSum)
            {
                comp.checksum = srcSum;
                changedMeta = true;
            }
        }
        for (kObject *c : node->getChildren())
            walk(c);
    };
    walk(scene->getRootNode());

    if (logSummary && panelConsole)
        panelConsole->addLog(found == 0 ? LogLevel::Warning : LogLevel::Info,
                             "[Script] Build: %d attached, %d compiled, %d failed.", found, okCount, failCount);

    if (changedMeta)
        projectSaved = false;
}

void Manager::applyInputBindings()
{
    if (!inputManager)
        return;

    // Rebuild digital-action bindings from the project's named input settings.
    // (Axes are bound in code by the runtime and are not authored here yet.)
    inputManager->clearActions();
    for (const auto &a : inputSettings.actions)
    {
        switch (a.device)
        {
        case INPUT_BINDING_MOUSE:
            inputManager->bindMouseButton(a.name, (unsigned int)a.binding);
            break;
        case INPUT_BINDING_GAMEPAD:
            inputManager->bindGamepadButton(a.name, (unsigned int)a.binding);
            break;
        case INPUT_BINDING_KEYBOARD:
        default:
            inputManager->bindKey(a.name, (unsigned int)a.binding);
            break;
        }
    }
}

void Manager::stepInput()
{
    if (!inputManager)
        return;

    inputManager->update();

    // Diagnostic: log action-state transitions so a latched action (a key whose
    // release event is never seen) is immediately visible in the debug log.
    if (inputManager->hasAction("Front"))
    {
        auto bit = [this](const char *a) { return inputManager->getAction(a) ? 1 : 0; };
        static int lastState = -1;
        int cur = (bit("Left") << 3) | (bit("Right") << 2) | (bit("Front") << 1) | bit("Back");
        if (cur != lastState)
        {
            lastState = cur;
            std::ofstream f("D:\\Projects\\Kemena3D\\animator_debug.log", std::ios::app);
            if (f.is_open())
                f << "[Input] L=" << bit("Left") << " R=" << bit("Right")
                  << " F=" << bit("Front") << " B=" << bit("Back") << std::endl;
        }
    }
}

void Manager::startScripts()
{
    if (!world)
        return;
    loadInputSettings();            // refresh bindings authored in Project Settings
    applyCursorSettings();          // refresh native cursor definitions + base path
    buildScripts();                 // checksum-gated compile of attached scripts
    applyInputBindings();           // configure named input from project settings
    world->setInputManager(inputManager); // scripts resolve getAction()/getAxis() here

    // Route the runtime audio/physics managers to the script host so audio and
    // physics APIs resolve inside Awake()/Start()/Update()/etc.
    if (kScriptManager *sm = world->getScriptManager())
    {
        sm->setAudioManager(gameAudioManager);
        sm->setPhysicsManager(physicsManager);
    }

    world->startScripts();          // Awake() + Start() across the scene
}

void Manager::stopScripts()
{
    if (world)
        world->stopScripts();
}

void Manager::pollScriptChanges(float dt)
{
    // File-watch: while the editor is idle, periodically recompile any script
    // whose source changed on disk. buildScripts() is checksum-gated, so this
    // only does real work when a .as file was actually saved.
    if (!projectOpened || !world)
        return;
    scriptWatchTimer += dt;
    if (scriptWatchTimer < 1.5f)
        return;
    scriptWatchTimer = 0.0f;
    buildScripts();
}

// ---------------------------------------------------------------------------
// Ingame UI button actions
// ---------------------------------------------------------------------------

// True when @p candidate is in @p root's descendant tree (never matches root).
static bool isDescendantObject(kObject *candidate, kObject *root)
{
    if (!candidate || !root)
        return false;
    std::function<bool(kObject *)> walk = [&](kObject *node) -> bool
    {
        if (!node)
            return false;
        for (kObject *c : node->getChildren())
        {
            if (!c)
                continue;
            if (c == candidate)
                return true;
            if (walk(c))
                return true;
        }
        return false;
    };
    return walk(root);
}

// Returns the live script instance on @p obj that exposes @p functionName as a
// zero-argument top-level function, or nullptr when none does.
static kScriptInstance *findScriptInstanceWithFunction(kObject *obj,
                                                       const kString &functionName,
                                                       kScriptManager *sm)
{
    if (!obj || !sm || functionName.empty())
        return nullptr;
    for (kScript &comp : obj->getScripts())
    {
        if (!comp.isActive)
            continue;
        kScriptInstance *inst = sm->getInstance(comp.uuid);
        if (!inst || !inst->valid || !inst->module)
            continue;
        asIScriptFunction *fn = inst->module->GetFunctionByName(functionName.c_str());
        if (!fn || fn->GetParamCount() != 0)
            continue;
        return inst;
    }
    return nullptr;
}

// Recursively finds the first descendant of @p root that exposes @p functionName.
static kObject *findDescendantWithScriptFunction(kObject *root,
                                                 const kString &functionName,
                                                 kScriptManager *sm)
{
    if (!root)
        return nullptr;
    for (kObject *child : root->getChildren())
    {
        if (!child)
            continue;
        if (findScriptInstanceWithFunction(child, functionName, sm))
            return child;
        if (kObject *hit = findDescendantWithScriptFunction(child, functionName, sm))
            return hit;
    }
    return nullptr;
}

bool Manager::invokeGuiButtonAction(const GuiWidget &widget, const kString &uiObjectUuid)
{
    if (!world || widget.actionFunctionName.empty())
        return false;
    kScriptManager *sm = world->getScriptManager();
    if (!sm)
        return false;

    kObject *uiObj = findObjectByUuid(uiObjectUuid);
    kObject *target = nullptr;

    switch (widget.actionTarget)
    {
        case GuiButtonActionTarget::Self:
            target = uiObj;
            break;

        case GuiButtonActionTarget::Children:
        {
            if (!uiObj)
                return false;
            // Prefer the explicitly selected child when it is still a descendant
            // of the UI object (handles prefabs/instances); otherwise search all
            // descendants for the first one that defines the function.
            if (!widget.actionObjectUuid.empty())
            {
                kObject *preferred = findObjectByUuid(widget.actionObjectUuid);
                if (preferred && isDescendantObject(preferred, uiObj) &&
                    findScriptInstanceWithFunction(preferred,
                                                   widget.actionFunctionName, sm))
                {
                    target = preferred;
                    break;
                }
            }
            target = findDescendantWithScriptFunction(uiObj,
                                                      widget.actionFunctionName, sm);
            break;
        }

        case GuiButtonActionTarget::SceneObject:
        default:
            if (!widget.actionObjectUuid.empty())
                target = findObjectByUuid(widget.actionObjectUuid);
            break;
    }

    if (!target)
        return false;

    kScriptInstance *inst = findScriptInstanceWithFunction(target,
                                                           widget.actionFunctionName, sm);
    if (!inst)
        return false;

    setActiveScriptContext(sm);
    setActiveScriptWorld(world);
    sm->setActiveObject(target);
    return sm->callFunction(inst, widget.actionFunctionName);
}

// ---------------------------------------------------------------------------
// Drag-and-drop helpers
// ---------------------------------------------------------------------------

// Recursive tree walk to find any descendant by UUID. The cheap findObjectByUuid
// only scans direct children of the scene root; reparenting and prefab-aware
// operations need the full tree.
static kObject *findInTree(kObject *node, const kString &uuid)
{
    if (!node)
        return nullptr;
    if (node->getUuid() == uuid)
        return node;
    for (kObject *child : node->getChildren())
    {
        kObject *found = findInTree(child, uuid);
        if (found)
            return found;
    }
    return nullptr;
}

fs::path Manager::findAssetPathByUuid(const kString &assetUuid)
{
    auto it = fileMap.find(assetUuid);
    if (it == fileMap.end())
        return {};
    return projectPath / "Assets" / it->second.path;
}

// Push an InstantiateCommand for a freshly-spawned subtree rooted at `root`.
// All instantiate-* helpers funnel through this so the resulting commands
// match in shape (and undo behavior).
static void pushInstantiateCommand(Manager *mgr, kObject *root)
{
    if (!root || !mgr || !mgr->getScene())
        return;
    auto cmd = std::make_unique<InstantiateCommand>();
    cmd->manager = mgr;
    cmd->root = root;
    cmd->parent = root->getParent();
    cmd->scene = mgr->getScene();
    // nextSibling: the sibling immediately following `root` in parent's
    // children list, or nullptr if it's the last child. Used by undo→redo
    // round-trips to preserve original sibling order.
    if (cmd->parent)
    {
        auto kids = cmd->parent->getChildren();
        for (size_t i = 0; i < kids.size(); ++i)
            if (kids[i] == root && i + 1 < kids.size())
            {
                cmd->nextSibling = kids[i + 1];
                break;
            }
    }
    cmd->attached = true;
    cmd->ownsSubtree = false;
    mgr->undoRedo.push(std::move(cmd));
}

kObject *Manager::instantiateAssetFromUuid(const kString &assetUuid, const kVec3 &positionHint)
{
    if (!projectOpened || !scene)
        return nullptr;

    auto it = fileMap.find(assetUuid);
    if (it == fileMap.end())
        return nullptr;
    const FileInfo &info = it->second;
    fs::path assetPath = projectPath / "Assets" / info.path;
    kAssetManager *am = getAssetManager();

    if (info.type == "mesh" || info.type == "meshInstance")
    {
        const bool isInstance = (info.type == "meshInstance");

        // Instanced copies reference their source mesh's imported geometry; the
        // scene node itself only carries a transform and the instancing key.
        kString geometryUuid = assetUuid;
        if (isInstance)
        {
            geometryUuid = getMeshInstanceSourceUuid(assetUuid);
            auto srcIt = fileMap.find(geometryUuid);
            if (srcIt == fileMap.end() || srcIt->second.type != "mesh")
            {
                std::cerr << "Instantiate: mesh instance '" << info.path
                          << "' has no valid source mesh.\n";
                return nullptr;
            }
        }

        // Imported mesh lives under Library/ImportedAssets/<uuid>.glb.
        fs::path glb = projectPath / "Library" / "ImportedAssets" / (geometryUuid + ".glb");
        kMesh *mesh = nullptr;
        if (fs::exists(glb))
            mesh = am->loadMesh(glb.string());
        if (!mesh)
            mesh = new kMesh();
        mesh->setRefName(geometryUuid); // remember source asset for save / re-import reload
        if (am)
            applyDefaultMaterial(mesh, am);
        assignImportChildUuidsRec(mesh);

        // Tag the imported hierarchy so every copy of this .inst asset shares
        // the same per-sub-mesh instancing keys.
        if (isInstance)
            assignInstanceKeysRec(mesh, geometryUuid, "0");

        mesh->setName(fs::path(info.path).stem().string());
        scene->addMesh(mesh);
        mesh->setPosition(positionHint);
        kString uuid = mesh->getUuid();

        if (panelHierarchy)
            panelHierarchy->refreshList();
        selectedObject = mesh;
        selectObject(uuid, true);
        projectSaved = false;
        refreshWindowTitle();
        pushInstantiateCommand(this, mesh);
        return mesh;
    }
    else if (info.type == "prefab")
    {
        // instantiatePrefabInScene already pushes its own InstantiateCommand
        // (added below), so we just forward.
        kObject *root = instantiatePrefabInScene(assetPath);
        if (root)
            root->setPosition(positionHint);
        return root;
    }
    else if (info.type == "audio" || info.type == "particle")
    {
        // Spawn an empty object carrying the descriptor. The descriptor is
        // stored on the kObject; runtime spawns the actual source at game-start.
        kObject *obj = new kObject();
        obj->setName(fs::path(info.path).stem().string());
        scene->addObject(obj);
        obj->setPosition(positionHint);

        if (info.type == "audio")
        {
            obj->setType(kNodeType::NODE_TYPE_AUDIO);
            kAudioSource src;
            src.uuid = generateUuid();
            src.audioFile = assetUuid; // reference the audio asset by its project UUID
            obj->addAudioSource(src);
            if (kAssetManager *am = getAssetManager())
                applyAudioIcon(obj, am);
        }
        else
        {
            // Particle objects are driven by their .particle asset: register the
            // link and copy the asset's runtime emitters onto the object. The
            // Inspector only offers "Edit Particle"; saving in the Particle
            // Editor refreshes these descriptors (see refreshParticleAsset).
            setObjectParticleAsset(obj->getUuid(), assetUuid);
            refreshObjectParticlesFromAsset(obj->getUuid());
            if (obj->getParticles().empty())
            {
                kParticle p;
                p.uuid = generateUuid();
                p.name = fs::path(info.path).stem().string();
                obj->addParticle(p);
            }
        }

        if (panelHierarchy)
            panelHierarchy->refreshList();
        selectedObject = obj;
        selectObject(obj->getUuid(), true);
        projectSaved = false;
        refreshWindowTitle();
        pushInstantiateCommand(this, obj);
        return obj;
    }

    else if (info.type == "ui")
    {
        // Ingame UI: a plain scene object that displays the referenced .ui
        // layout in the Game panel while the object is active. The asset link
        // is kept in the editor-side registry (see g_objectUiAssets) and is
        // written to the world file as an extra "ui" key on the object.
        kObject *obj = new kObject();
        obj->setName(fs::path(info.path).stem().string());
        scene->addObject(obj);
        obj->setPosition(positionHint);
        setObjectUiAsset(obj->getUuid(), assetUuid);

        // Parse (and cache) the layout now so invalid files are flagged early
        // and the Game panel picks it up on the very next frame.
        getGuiLayoutForAsset(assetUuid);

        if (panelHierarchy)
            panelHierarchy->refreshList();
        selectedObject = obj;
        selectObject(obj->getUuid(), true);
        projectSaved = false;
        refreshWindowTitle();
        pushInstantiateCommand(this, obj);
        return obj;
    }

    // Unknown / unsupported asset type — silently no-op.
    return nullptr;
}

// ---------------------------------------------------------------------------
// Ingame UI (.ui) object registry accessors
// ---------------------------------------------------------------------------

const std::unordered_map<kString, kString> &Manager::getObjectUiAssets() const
{
    return g_objectUiAssets;
}

void Manager::setObjectUiAsset(const kString &objectUuid, const kString &uiAssetUuid)
{
    if (objectUuid.empty())
        return;
    if (uiAssetUuid.empty())
        g_objectUiAssets.erase(objectUuid);
    else
        g_objectUiAssets[objectUuid] = uiAssetUuid;
    // Runtime text/typewriter state belongs to the previous layout instance.
    uiRuntimeWidgets.erase(objectUuid);
}

kString Manager::getObjectUiAsset(const kString &objectUuid) const
{
    auto it = g_objectUiAssets.find(objectUuid);
    return (it == g_objectUiAssets.end()) ? kString("") : it->second;
}

Manager::UiObjectSettings Manager::getUiObjectSettings(const kString &objectUuid) const
{
    auto it = g_objectUiSettings.find(objectUuid);
    return (it == g_objectUiSettings.end()) ? UiObjectSettings{} : it->second;
}

void Manager::setUiObjectSettings(const kString &objectUuid, const UiObjectSettings &settings)
{
    if (objectUuid.empty())
        return;
    g_objectUiSettings[objectUuid] = settings;
}

void Manager::clearObjectUiAssets()
{
    g_objectUiAssets.clear();
    g_objectUiSettings.clear();
    guiLayoutCache.clear();
    guiLayoutCacheMtime.clear();
    uiRuntimeWidgets.clear();
}

// ---------------------------------------------------------------------------
// Particle (.particle) object registry
//
// Emitter properties are authored in the Particle Editor; the Inspector only
// links to the asset. A scene object stores inline kParticle descriptors (so
// the runtime can play them without the editor), but the .particle file is the
// source of truth: they are rebuilt from it whenever the file is saved and
// when a world is loaded.
// ---------------------------------------------------------------------------

const std::unordered_map<kString, kString> &Manager::getObjectParticleAssets() const
{
    return g_objectParticleAssets;
}

void Manager::setObjectParticleAsset(const kString &objectUuid, const kString &particleAssetUuid)
{
    if (objectUuid.empty())
        return;
    if (particleAssetUuid.empty())
        g_objectParticleAssets.erase(objectUuid);
    else
        g_objectParticleAssets[objectUuid] = particleAssetUuid;
}

kString Manager::getObjectParticleAsset(const kString &objectUuid) const
{
    auto it = g_objectParticleAssets.find(objectUuid);
    return (it == g_objectParticleAssets.end()) ? kString("") : it->second;
}

void Manager::clearObjectParticleAssets()
{
    g_objectParticleAssets.clear();
}

kString Manager::findAssetUuidByFilePath(const std::string &filePath) const
{
    if (filePath.empty())
        return {};

    std::error_code ec;
    fs::path p(filePath);
    if (!p.is_absolute() && !projectPath.empty())
    {
        const fs::path fromProject = projectPath / p;
        const fs::path fromAssets = projectPath / "Assets" / p;
        if (fs::exists(fromProject, ec))
            p = fromProject;
        else if (fs::exists(fromAssets, ec))
            p = fromAssets;
    }

    // Normalise to an Assets-relative, forward-slash, lower-case path.
    std::string rel;
    if (!projectPath.empty())
    {
        const fs::path r = fs::relative(p, projectPath / "Assets", ec);
        rel = ec ? p.generic_string() : r.generic_string();
    }
    else
    {
        rel = p.generic_string();
    }
    std::transform(rel.begin(), rel.end(), rel.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    std::replace(rel.begin(), rel.end(), '\\', '/');

    const std::string fileOnly = fs::path(rel).filename().string();
    kString fileFallback;
    int fileMatches = 0;

    for (const auto &entry : fileMap)
    {
        std::string cand = entry.second.path;
        std::transform(cand.begin(), cand.end(), cand.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        std::replace(cand.begin(), cand.end(), '\\', '/');

        if (cand == rel)
            return entry.first;
        if (cand.size() > rel.size() &&
            cand.compare(cand.size() - rel.size(), rel.size(), rel) == 0)
            return entry.first;
        if (rel.size() > cand.size() &&
            rel.compare(rel.size() - cand.size(), cand.size(), cand) == 0)
            return entry.first;
        if (!fileOnly.empty() && fs::path(cand).filename().string() == fileOnly)
        {
            fileFallback = entry.first;
            ++fileMatches;
        }
    }
    return fileMatches == 1 ? fileFallback : kString();
}

std::vector<kParticle> Manager::buildParticleEmittersFromAsset(const kString &particleAssetUuid)
{
    std::vector<kParticle> out;
    if (particleAssetUuid.empty())
        return out;

    auto it = fileMap.find(particleAssetUuid);
    if (it == fileMap.end() || it->second.type != "particle")
        return out;

    fs::path path(it->second.path.c_str());
    if (path.is_relative() && !projectPath.empty())
        path = projectPath / "Assets" / path;

    ParticleDoc doc;
    if (!loadParticleDocFromFile(path.string(), doc))
        return out;

    return buildParticleRuntimeEmitters(doc,
        [this](const std::string &meshUuid) -> std::string
        {
            auto mit = fileMap.find(meshUuid);
            if (mit == fileMap.end())
                return {};
            fs::path mp(mit->second.path.c_str());
            if (mp.is_relative() && !projectPath.empty())
                mp = projectPath / "Assets" / mp;
            return mp.string();
        },
        [this](const std::string &audioUuid) -> std::string
        {
            fs::path ap = resolveAudioAssetPath(audioUuid);
            return ap.empty() ? std::string() : ap.string();
        });
}

bool Manager::refreshObjectParticlesFromAsset(const kString &objectUuid)
{
    const kString assetUuid = getObjectParticleAsset(objectUuid);
    if (assetUuid.empty())
        return false;

    kObject *obj = findObjectByUuid(objectUuid);
    if (!obj)
        return false;

    std::vector<kParticle> emitters = buildParticleEmittersFromAsset(assetUuid);
    if (emitters.empty())
        return false;

    // kParticleManager keys emitters by descriptor UUID, so two objects sharing
    // one .particle asset must not carry identical emitter ids.
    for (kParticle &p : emitters)
        p.uuid = objectUuid + "_" + p.uuid;

    auto &parts = obj->getParticles();
    parts.clear();
    for (kParticle &p : emitters)
        obj->addParticle(p);
    return true;
}

void Manager::refreshParticleAsset(const kString &particleAssetUuid)
{
    if (particleAssetUuid.empty())
        return;

    // UI Particle widgets cache the parsed emitters per asset; drop them so the
    // next paint re-reads the saved document.
    invalidateGuiParticleAssetCache(particleAssetUuid);

    bool touchedAny = false;
    for (const auto &kv : g_objectParticleAssets)
    {
        if (kv.second != particleAssetUuid)
            continue;
        if (refreshObjectParticlesFromAsset(kv.first))
            touchedAny = true;
    }

    if (touchedAny)
    {
        // Restart a running simulation so the scene shows the new effect now.
        // A running simulation is either Play mode or the Cinematic editor's
        // isolated preview (which steps the world's particle system too), so
        // gate on the world rather than on the play state. Clearing the manager
        // drops the emitters built from the previous descriptors first —
        // otherwise the refreshed descriptors could register alongside them and
        // the scene would show the effect twice.
        if (kWorld *w = getWorld())
        {
            if (w->getParticlesRunning())
            {
                w->stopParticles();
                w->startParticles();
                if (kParticleManager *pm = w->getParticleManager())
                    pm->setPaused(false);
            }
        }
        projectSaved = false;
        refreshWindowTitle();
        if (panelHierarchy)
            panelHierarchy->refreshList();
    }
}

void Manager::refreshAllObjectParticlesFromAssets()
{
    for (const auto &kv : g_objectParticleAssets)
        refreshObjectParticlesFromAsset(kv.first);
}

void Manager::openParticleAssetInEditor(const kString &particleAssetUuid)
{
    if (particleAssetUuid.empty())
        return;
    auto it = fileMap.find(particleAssetUuid);
    if (it == fileMap.end() || it->second.type != "particle")
        return;

    fs::path path(it->second.path.c_str());
    if (path.is_relative() && !projectPath.empty())
        path = projectPath / "Assets" / path;

    if (panelParticle)
    {
        panelParticle->openFile(path.string());
        // Particle Preview lives in the Particle Editor's own viewport.
        setParticlePreviewEnabled(true);
        updateParticlePreview(0.0f);
    }
    pendingOpenParticleEditor = true;
}

void Manager::onParticleAssetSaved(const std::string &filePath)
{
    if (filePath.empty())
        return;

    kString assetUuid = findAssetUuidByFilePath(filePath);
    if (assetUuid.empty() && projectOpened)
    {
        // A file created with "Save As" (or dropped into Assets/ by hand) is
        // not in the asset table yet; rescan so the link can be resolved.
        checkAssetChange();
        assetUuid = findAssetUuidByFilePath(filePath);
    }
    if (assetUuid.empty())
        return;

    // Linked scene objects, the running simulation and UI Particle widgets all
    // reload from the saved file.
    refreshParticleAsset(assetUuid);
}

std::shared_ptr<GuiLayout> Manager::getGuiLayoutForAsset(const kString &uiAssetUuid)
{
    if (uiAssetUuid.empty())
        return nullptr;

    fs::path path = findAssetPathByUuid(uiAssetUuid);
    if (path.empty() || !fs::exists(path))
    {
        guiLayoutCache.erase(uiAssetUuid);
        guiLayoutCacheMtime.erase(uiAssetUuid);
        return nullptr;
    }

    std::error_code ec;
    fs::file_time_type mtime = fs::last_write_time(path, ec);

    // Serve the cached parse while the file is unchanged.
    auto cached = guiLayoutCache.find(uiAssetUuid);
    if (cached != guiLayoutCache.end() && !ec)
    {
        auto mt = guiLayoutCacheMtime.find(uiAssetUuid);
        if (mt != guiLayoutCacheMtime.end() && mt->second == mtime)
            return cached->second;
    }

    auto layout = std::make_shared<GuiLayout>();
    if (!loadGuiLayoutFromFile(path.string(), *layout))
        return nullptr;

    guiLayoutCache[uiAssetUuid] = layout;
    if (!ec)
        guiLayoutCacheMtime[uiAssetUuid] = mtime;
    return layout;
}

// ---------------------------------------------------------------------------
// Runtime UI text and typewriter effect
// ---------------------------------------------------------------------------
namespace
{
    int uiTypewriterCharBytes(unsigned char c)
    {
        if (c < 0x80) return 1;
        if ((c & 0xE0) == 0xC0) return 2;
        if ((c & 0xF0) == 0xE0) return 3;
        if ((c & 0xF8) == 0xF0) return 4;
        return 1;
    }

    uint32_t uiTypewriterDecodeUtf8(const std::string &s, size_t pos, size_t &next)
    {
        const unsigned char lead = (unsigned char)s[pos];
        const int bytes = uiTypewriterCharBytes(lead);
        if (pos + (size_t)bytes > s.size())
        {
            next = pos + 1;
            return lead;
        }
        for (int i = 1; i < bytes; ++i)
        {
            if (((unsigned char)s[pos + i] & 0xC0) != 0x80)
            {
                next = pos + 1;
                return lead;
            }
        }

        uint32_t cp = 0;
        if (bytes == 1)
            cp = lead;
        else if (bytes == 2)
            cp = ((uint32_t)(lead & 0x1F) << 6) |
                 (uint32_t)((unsigned char)s[pos + 1] & 0x3F);
        else if (bytes == 3)
            cp = ((uint32_t)(lead & 0x0F) << 12) |
                 ((uint32_t)((unsigned char)s[pos + 1] & 0x3F) << 6) |
                 (uint32_t)((unsigned char)s[pos + 2] & 0x3F);
        else
            cp = ((uint32_t)(lead & 0x07) << 18) |
                 ((uint32_t)((unsigned char)s[pos + 1] & 0x3F) << 12) |
                 ((uint32_t)((unsigned char)s[pos + 2] & 0x3F) << 6) |
                 (uint32_t)((unsigned char)s[pos + 3] & 0x3F);
        next = pos + (size_t)bytes;
        return cp;
    }

    bool uiTypewriterIsPausePunctuation(uint32_t cp)
    {
        switch (cp)
        {
        case '.': case '!': case '?': case ',': case ';': case ':':
        case 0x2026: // …
        case 0x2014: // —
        case 0x2013: // –
            return true;
        default:
            return false;
        }
    }

    std::string uiTypewriterVisiblePrefix(const std::string &source, float elapsed,
                                          float startDelay, float charsPerSecond,
                                          float punctuationPause, bool *complete)
    {
        if (complete)
            *complete = false;
        if (source.empty())
        {
            if (complete)
                *complete = true;
            return std::string();
        }
        if (charsPerSecond <= 0.0f)
        {
            if (complete)
                *complete = true;
            return source;
        }

        const float local = elapsed - std::max(0.0f, startDelay);
        if (local <= 0.0f)
            return std::string();

        const float interval = 1.0f / charsPerSecond;
        const float pause = std::max(0.0f, punctuationPause);
        float revealAt = interval; // the first character appears after one interval
        size_t pos = 0;
        size_t revealed = 0;
        while (pos < source.size())
        {
            size_t next = pos + 1;
            const uint32_t cp = uiTypewriterDecodeUtf8(source, pos, next);
            if (revealAt > local)
                break;
            revealed = next;
            pos = next;
            revealAt += interval;
            if (uiTypewriterIsPausePunctuation(cp))
                revealAt += pause;
        }

        if (complete)
            *complete = (revealed >= source.size());
        return source.substr(0, revealed);
    }
}

bool Manager::setUiWidgetText(const kString &objectUuid, int widgetId, const std::string &text)
{
    if (objectUuid.empty() || !findObjectByUuid(objectUuid))
        return false;
    auto assetIt = g_objectUiAssets.find(objectUuid);
    if (assetIt == g_objectUiAssets.end() || assetIt->second.empty())
        return false;
    auto layout = getGuiLayoutForAsset(assetIt->second);
    if (!layout)
        return false;
    GuiWidget *widget = layout->findWidget(widgetId);
    if (!widget)
        return false;
    if (widget->type != GuiWidgetType::Text &&
        widget->type != GuiWidgetType::Button &&
        widget->type != GuiWidgetType::InputField)
        return false;

    auto &state = uiRuntimeWidgets[objectUuid][widgetId];
    state.hasTextOverride = true;
    state.textOverride = text;
    // Changing text must not auto-restart the effect. Show the new text in full
    // until the script explicitly calls playUiTypewriter().
    state.typewriterPlaying = false;
    state.typewriterElapsed = 0.0f;
    state.typewriterSource.clear();
    return true;
}

bool Manager::playUiTypewriter(const kString &objectUuid, int widgetId)
{
    if (objectUuid.empty() || !findObjectByUuid(objectUuid))
        return false;
    auto assetIt = g_objectUiAssets.find(objectUuid);
    if (assetIt == g_objectUiAssets.end() || assetIt->second.empty())
        return false;
    auto layout = getGuiLayoutForAsset(assetIt->second);
    if (!layout)
        return false;
    GuiWidget *widget = layout->findWidget(widgetId);
    if (!widget || widget->type != GuiWidgetType::Text || !widget->typewriterEnabled)
        return false;

    auto &state = uiRuntimeWidgets[objectUuid][widgetId];
    const std::string &source = state.hasTextOverride ? state.textOverride : widget->text;
    state.typewriterSource = source;
    state.typewriterElapsed = 0.0f;
    state.typewriterPlaying = !source.empty();
    return true;
}

bool Manager::completeUiTypewriter(const kString &objectUuid, int widgetId)
{
    if (objectUuid.empty() || !findObjectByUuid(objectUuid))
        return false;
    auto assetIt = g_objectUiAssets.find(objectUuid);
    if (assetIt == g_objectUiAssets.end() || assetIt->second.empty())
        return false;
    auto layout = getGuiLayoutForAsset(assetIt->second);
    if (!layout)
        return false;
    GuiWidget *widget = layout->findWidget(widgetId);
    if (!widget || widget->type != GuiWidgetType::Text || !widget->typewriterEnabled)
        return false;

    auto objectIt = uiRuntimeWidgets.find(objectUuid);
    if (objectIt != uiRuntimeWidgets.end())
    {
        auto widgetIt = objectIt->second.find(widgetId);
        if (widgetIt != objectIt->second.end())
        {
            widgetIt->second.typewriterPlaying = false;
            widgetIt->second.typewriterElapsed = 0.0f;
            widgetIt->second.typewriterSource.clear();
        }
    }
    return true;
}

bool Manager::isUiTypewriterPlaying(const kString &objectUuid, int widgetId) const
{
    auto objectIt = uiRuntimeWidgets.find(objectUuid);
    if (objectIt == uiRuntimeWidgets.end())
        return false;
    auto widgetIt = objectIt->second.find(widgetId);
    return widgetIt != objectIt->second.end() && widgetIt->second.typewriterPlaying;
}

void Manager::updateUiRuntime(float dt)
{
    if (uiRuntimeWidgets.empty())
        return;
    if (dt < 0.0f)
        dt = 0.0f;

    for (auto objectIt = uiRuntimeWidgets.begin(); objectIt != uiRuntimeWidgets.end();)
    {
        const kString &objectUuid = objectIt->first;
        kObject *object = findObjectByUuid(objectUuid);
        auto assetIt = g_objectUiAssets.find(objectUuid);
        if (!object || assetIt == g_objectUiAssets.end() || assetIt->second.empty())
        {
            objectIt = uiRuntimeWidgets.erase(objectIt);
            continue;
        }

        auto layout = getGuiLayoutForAsset(assetIt->second);
        if (!layout)
        {
            ++objectIt;
            continue;
        }

        for (auto stateIt = objectIt->second.begin(); stateIt != objectIt->second.end();)
        {
            UiWidgetRuntimeState &state = stateIt->second;
            if (state.typewriterPlaying)
            {
                GuiWidget *widget = layout->findWidget(stateIt->first);
                if (!widget || widget->type != GuiWidgetType::Text ||
                    !widget->typewriterEnabled)
                {
                    state.typewriterPlaying = false;
                    state.typewriterElapsed = 0.0f;
                    state.typewriterSource.clear();
                }
                else
                {
                    const std::string &effective =
                        state.hasTextOverride ? state.textOverride : widget->text;
                    if (effective != state.typewriterSource)
                    {
                        // The layout or script changed the text without calling
                        // play again: stop and show the current full text.
                        state.typewriterPlaying = false;
                        state.typewriterElapsed = 0.0f;
                        state.typewriterSource.clear();
                    }
                    else
                    {
                        state.typewriterElapsed += dt;
                        bool complete = false;
                        uiTypewriterVisiblePrefix(state.typewriterSource,
                                                  state.typewriterElapsed,
                                                  widget->typewriterStartDelay,
                                                  widget->typewriterCharsPerSecond,
                                                  widget->typewriterPunctuationPause,
                                                  &complete);
                        if (complete)
                        {
                            state.typewriterPlaying = false;
                            state.typewriterElapsed = 0.0f;
                            state.typewriterSource.clear();
                        }
                    }
                }
            }

            if (!state.typewriterPlaying && !state.hasTextOverride)
                stateIt = objectIt->second.erase(stateIt);
            else
                ++stateIt;
        }

        if (objectIt->second.empty())
            objectIt = uiRuntimeWidgets.erase(objectIt);
        else
            ++objectIt;
    }
}

void Manager::clearUiRuntimeState()
{
    uiRuntimeWidgets.clear();
}

void Manager::buildUiRuntimeTextMap(const kString &objectUuid,
                                    GuiWidgetRuntimeTextMap &out)
{
    out.clear();
    auto objectIt = uiRuntimeWidgets.find(objectUuid);
    if (objectIt == uiRuntimeWidgets.end())
        return;
    auto assetIt = g_objectUiAssets.find(objectUuid);
    if (assetIt == g_objectUiAssets.end() || assetIt->second.empty())
        return;
    auto layout = getGuiLayoutForAsset(assetIt->second);
    if (!layout)
        return;

    for (auto &entry : objectIt->second)
    {
        const int widgetId = entry.first;
        UiWidgetRuntimeState &state = entry.second;
        GuiWidget *widget = layout->findWidget(widgetId);
        if (!widget)
            continue;
        if (widget->type != GuiWidgetType::Text &&
            widget->type != GuiWidgetType::Button &&
            widget->type != GuiWidgetType::InputField)
            continue;

        const std::string &effective =
            state.hasTextOverride ? state.textOverride : widget->text;
        bool hasEntry = state.hasTextOverride;
        std::string visible = effective;

        if (state.typewriterPlaying)
        {
            if (widget->type != GuiWidgetType::Text ||
                !widget->typewriterEnabled ||
                effective != state.typewriterSource)
            {
                state.typewriterPlaying = false;
                state.typewriterElapsed = 0.0f;
                state.typewriterSource.clear();
            }
            else
            {
                bool complete = false;
                visible = uiTypewriterVisiblePrefix(state.typewriterSource,
                                                    state.typewriterElapsed,
                                                    widget->typewriterStartDelay,
                                                    widget->typewriterCharsPerSecond,
                                                    widget->typewriterPunctuationPause,
                                                    &complete);
                if (complete)
                {
                    state.typewriterPlaying = false;
                    state.typewriterElapsed = 0.0f;
                    state.typewriterSource.clear();
                    visible = effective;
                }
                else
                {
                    hasEntry = true;
                }
            }
        }

        if (hasEntry || state.typewriterPlaying)
            out[widgetId] = GuiWidgetRuntimeText{ visible, effective };
    }
}

// --- Script-facing UI text / typewriter functions -------------------------
static Manager *g_uiScriptManager = nullptr;

static kObject *uiScriptResolveTarget(const std::string &target)
{
    if (!g_uiScriptManager || target.empty())
        return nullptr;
    if (kObject *object = g_uiScriptManager->findObjectByUuid(target))
        return object;
    if (kWorld *world = g_uiScriptManager->getWorld())
    {
        std::function<kObject *(kObject *)> findByName =
            [&](kObject *node) -> kObject *
        {
            for (kObject *child : node->getChildren())
            {
                if (child && child->getName() == target)
                    return child;
                if (kObject *hit = findByName(child))
                    return hit;
            }
            return nullptr;
        };
        for (kScene *scene : world->getScenes())
        {
            if (!scene)
                continue;
            if (kObject *root = scene->getRootNode())
            {
                if (root->getName() == target)
                    return root;
                if (kObject *hit = findByName(root))
                    return hit;
            }
        }
    }
    return nullptr;
}

static kObject *uiScriptSelfObject()
{
    if (!g_uiScriptManager)
        return nullptr;
    if (kWorld *world = g_uiScriptManager->getWorld())
    {
        if (kScriptManager *manager = world->getScriptManager())
            return manager->getActiveObject();
    }
    return nullptr;
}

static bool uiScriptSetText(const std::string &target, int widgetId,
                            const std::string &text)
{
    kObject *object = uiScriptResolveTarget(target);
    return object && g_uiScriptManager &&
           g_uiScriptManager->setUiWidgetText(object->getUuid(), widgetId, text);
}

static bool uiScriptSetTextSelf(int widgetId, const std::string &text)
{
    kObject *object = uiScriptSelfObject();
    return object && g_uiScriptManager &&
           g_uiScriptManager->setUiWidgetText(object->getUuid(), widgetId, text);
}

static bool uiScriptPlayTypewriter(const std::string &target, int widgetId)
{
    kObject *object = uiScriptResolveTarget(target);
    return object && g_uiScriptManager &&
           g_uiScriptManager->playUiTypewriter(object->getUuid(), widgetId);
}

static bool uiScriptPlayTypewriterSelf(int widgetId)
{
    kObject *object = uiScriptSelfObject();
    return object && g_uiScriptManager &&
           g_uiScriptManager->playUiTypewriter(object->getUuid(), widgetId);
}

static bool uiScriptCompleteTypewriter(const std::string &target, int widgetId)
{
    kObject *object = uiScriptResolveTarget(target);
    return object && g_uiScriptManager &&
           g_uiScriptManager->completeUiTypewriter(object->getUuid(), widgetId);
}

static bool uiScriptCompleteTypewriterSelf(int widgetId)
{
    kObject *object = uiScriptSelfObject();
    return object && g_uiScriptManager &&
           g_uiScriptManager->completeUiTypewriter(object->getUuid(), widgetId);
}

static bool uiScriptIsTypewriterPlaying(const std::string &target, int widgetId)
{
    kObject *object = uiScriptResolveTarget(target);
    return object && g_uiScriptManager &&
           g_uiScriptManager->isUiTypewriterPlaying(object->getUuid(), widgetId);
}

static bool uiScriptIsTypewriterPlayingSelf(int widgetId)
{
    kObject *object = uiScriptSelfObject();
    return object && g_uiScriptManager &&
           g_uiScriptManager->isUiTypewriterPlaying(object->getUuid(), widgetId);
}

// --- UI widget handle script helpers ----------------------------------------
// kUiText@ / kUiImage@ / ... handles share the kUiWidget backing record; the
// methods forward to the per-object UI runtime by (objectUuid, widgetId).

template <int KIND>
static kUiWidget *uiScriptGetWidget(const std::string &target, int widgetId)
{
    kObject *object = uiScriptResolveTarget(target);
    if (!object)
        return nullptr;
    return uiScriptWidgetHandle(object->getUuid(), widgetId, KIND);
}

template <int KIND>
static kUiWidget *uiScriptGetWidgetSelf(int widgetId)
{
    kObject *object = uiScriptSelfObject();
    if (!object)
        return nullptr;
    return uiScriptWidgetHandle(object->getUuid(), widgetId, KIND);
}

template <int KIND>
static void registerUiKindFactories(asIScriptEngine *engine, kScriptManager *scriptManager,
                                    const char *typeName)
{
    // "kUiText" -> "getUiText", "kUiImage" -> "getUiImage", ...
    const std::string base(typeName + 1);
    const std::string declObj =
        std::string(typeName) + "@ get" + base + "(const string &in uiObject, int widgetId)";
    const std::string declSelf =
        std::string(typeName) + "@ get" + base + "(int widgetId)";
    if (engine->GetGlobalFunctionByDecl(declObj.c_str()) == nullptr)
        scriptManager->registerGlobalFunction(declObj, asFUNCTION(uiScriptGetWidget<KIND>));
    if (engine->GetGlobalFunctionByDecl(declSelf.c_str()) == nullptr)
        scriptManager->registerGlobalFunction(declSelf, asFUNCTION(uiScriptGetWidgetSelf<KIND>));
}

static bool uiWidgetScriptSetText(kUiWidget *w, const std::string &text)
{
    return w && g_uiScriptManager && !w->objectUuid.empty() &&
           g_uiScriptManager->setUiWidgetText(w->objectUuid, w->widgetId, text);
}

static bool uiWidgetScriptPlayTypewriter(kUiWidget *w)
{
    return w && g_uiScriptManager && !w->objectUuid.empty() &&
           g_uiScriptManager->playUiTypewriter(w->objectUuid, w->widgetId);
}

static bool uiWidgetScriptCompleteTypewriter(kUiWidget *w)
{
    return w && g_uiScriptManager && !w->objectUuid.empty() &&
           g_uiScriptManager->completeUiTypewriter(w->objectUuid, w->widgetId);
}

static bool uiWidgetScriptIsTypewriterPlaying(kUiWidget *w)
{
    return w && g_uiScriptManager && !w->objectUuid.empty() &&
           g_uiScriptManager->isUiTypewriterPlaying(w->objectUuid, w->widgetId);
}

void Manager::registerUiScriptFunctions()
{
    if (!world)
        return;
    kScriptManager *scriptManager = world->getScriptManager();
    if (!scriptManager)
        return;
    asIScriptEngine *engine = scriptManager->getEngine();
    if (!engine)
        return;

    g_uiScriptManager = this;
    auto add = [&](const char *declaration, asSFuncPtr function)
    {
        if (engine->GetGlobalFunctionByDecl(declaration) == nullptr)
            scriptManager->registerGlobalFunction(declaration, function);
    };

    add("bool setUiText(const string &in uiObject, int widgetId, const string &in text)",
        asFUNCTION(uiScriptSetText));
    add("bool setUiText(int widgetId, const string &in text)",
        asFUNCTION(uiScriptSetTextSelf));
    add("bool playUiTypewriter(const string &in uiObject, int widgetId)",
        asFUNCTION(uiScriptPlayTypewriter));
    add("bool playUiTypewriter(int widgetId)",
        asFUNCTION(uiScriptPlayTypewriterSelf));
    add("bool completeUiTypewriter(const string &in uiObject, int widgetId)",
        asFUNCTION(uiScriptCompleteTypewriter));
    add("bool completeUiTypewriter(int widgetId)",
        asFUNCTION(uiScriptCompleteTypewriterSelf));
    add("bool isUiTypewriterPlaying(const string &in uiObject, int widgetId)",
        asFUNCTION(uiScriptIsTypewriterPlaying));
    add("bool isUiTypewriterPlaying(int widgetId)",
        asFUNCTION(uiScriptIsTypewriterPlayingSelf));

    // --- UI widget handle types: methods + per-kind factories ----------------
    // The handle types themselves are registered by the SDK's
    // registerScriptBindings(); here we add the editor-side behaviour that
    // forwards to the live UI runtime, plus getUi<Kind>(...) factories.
    for (kScriptVarType uit : kScriptUiVarTypes())
    {
        const char *tn = kScriptVarTypeUiHandleName(uit);
        if (!tn || !tn[0])
            continue;
        engine->RegisterObjectMethod(tn, "bool setText(const string &in)",
                                     asFUNCTION(uiWidgetScriptSetText), asCALL_CDECL_OBJFIRST);
        engine->RegisterObjectMethod(tn, "bool playTypewriter()",
                                     asFUNCTION(uiWidgetScriptPlayTypewriter), asCALL_CDECL_OBJFIRST);
        engine->RegisterObjectMethod(tn, "bool completeTypewriter()",
                                     asFUNCTION(uiWidgetScriptCompleteTypewriter), asCALL_CDECL_OBJFIRST);
        engine->RegisterObjectMethod(tn, "bool isTypewriterPlaying() const",
                                     asFUNCTION(uiWidgetScriptIsTypewriterPlaying), asCALL_CDECL_OBJFIRST);
    }

    registerUiKindFactories<(int)kScriptVarType::UiText>(engine, scriptManager, "kUiText");
    registerUiKindFactories<(int)kScriptVarType::UiImage>(engine, scriptManager, "kUiImage");
    registerUiKindFactories<(int)kScriptVarType::UiPanel>(engine, scriptManager, "kUiPanel");
    registerUiKindFactories<(int)kScriptVarType::UiButton>(engine, scriptManager, "kUiButton");
    registerUiKindFactories<(int)kScriptVarType::UiSpacer>(engine, scriptManager, "kUiSpacer");
    registerUiKindFactories<(int)kScriptVarType::UiLine>(engine, scriptManager, "kUiLine");
    registerUiKindFactories<(int)kScriptVarType::UiScrollView>(engine, scriptManager, "kUiScrollView");
    registerUiKindFactories<(int)kScriptVarType::UiProgressBar>(engine, scriptManager, "kUiProgressBar");
    registerUiKindFactories<(int)kScriptVarType::UiToggle>(engine, scriptManager, "kUiToggle");
    registerUiKindFactories<(int)kScriptVarType::UiSlider>(engine, scriptManager, "kUiSlider");
    registerUiKindFactories<(int)kScriptVarType::UiInputField>(engine, scriptManager, "kUiInputField");
    registerUiKindFactories<(int)kScriptVarType::UiParticle>(engine, scriptManager, "kUiParticle");
}

// Creates a scene object that displays an Ingame UI (.ui) layout in the Game
// panel. Reuses the drag-and-drop instancing path (instantiateAssetFromUuid,
// "ui" branch): it creates the scene object, binds the .ui asset link, selects
// the new object and pushes an undo command. No .ui asset is written to disk.
void Manager::createUiObject(const kString &uiAssetUuid)
{
    if (!projectOpened || !scene)
        return;

    kString assetUuid = uiAssetUuid;

    // No explicit asset picked: fall back to the .ui asset selected in the
    // Project panel, if any.
    if (assetUuid.empty() && panelProject)
    {
        PanelProject::SelectedProjectAsset selection = panelProject->getProjectSelection();
        if (selection.count == 1 && !selection.isFolder &&
            selection.fileType == "ui" && !selection.uuid.empty())
            assetUuid = selection.uuid;
    }

    if (assetUuid.empty())
        return;

    instantiateAssetFromUuid(assetUuid);
}

// Returns the sibling immediately following `obj` in its parent's children
// list, or nullptr if `obj` is the last child or has no parent. Used to
// snapshot sibling order for reparent/reorder undo.
static kObject *nextSiblingOf(kObject *obj)
{
    if (!obj || !obj->getParent())
        return nullptr;
    auto kids = obj->getParent()->getChildren();
    for (size_t i = 0; i < kids.size(); ++i)
        if (kids[i] == obj && i + 1 < kids.size())
            return kids[i + 1];
    return nullptr;
}

// Insert `child` before `beforeSibling` in `parent`'s children list. Mirror
// of the helper in commands.cpp (kept duplicated to avoid leaking it through
// a public header).
static void insertBefore(kObject *parent, kObject *child, kObject *beforeSibling)
{
    if (!parent || !child)
        return;
    child->detachFromParent();
    if (!beforeSibling)
    {
        child->setParent(parent);
        return;
    }
    auto kids = parent->getChildren();
    std::vector<kObject *> tail;
    bool found = false;
    for (kObject *k : kids)
    {
        if (k == beforeSibling)
            found = true;
        if (found)
            tail.push_back(k);
    }
    for (kObject *k : tail)
        k->detachFromParent();
    child->setParent(parent);
    for (kObject *k : tail)
        k->setParent(parent);
}

void Manager::reparentObject(const kString &uuid, const kString &newParentUuid)
{
    if (!scene)
        return;
    kObject *obj = findInTree(scene->getRootNode(), uuid);
    if (!obj)
        return;

    kObject *newParent = newParentUuid.empty()
                             ? scene->getRootNode()
                             : findInTree(scene->getRootNode(), newParentUuid);
    if (!newParent)
        return;

    // Refuse the move if it would create a cycle (new parent is the obj or
    // a descendant of it).
    for (kObject *p = newParent; p != nullptr; p = p->getParent())
        if (p == obj)
            return;

    if (obj->getParent() == newParent)
        return;

    auto cmd = std::make_unique<ReparentCommand>();
    cmd->manager = this;
    cmd->objUuid = uuid;
    cmd->oldParent = obj->getParent();
    cmd->oldNextSibling = nextSiblingOf(obj);
    cmd->oldLocalPos = obj->getPosition();
    cmd->oldLocalRot = obj->getRotation();
    cmd->oldLocalScale = obj->getScale();

    // Reparent while preserving the object's world transform so the user
    // doesn't see the object jump when dragging it under a new parent.
    obj->setParentKeepTransform(newParent);

    cmd->newParent = newParent;
    cmd->newNextSibling = nextSiblingOf(obj);
    cmd->newLocalPos = obj->getPosition();
    cmd->newLocalRot = obj->getRotation();
    cmd->newLocalScale = obj->getScale();
    undoRedo.push(std::move(cmd));

    if (panelHierarchy)
        panelHierarchy->refreshList();
    dirtySceneOctrees();
    projectSaved = false;
    refreshWindowTitle();
}

void Manager::reorderBefore(const kString &uuid, const kString &siblingUuid)
{
    if (!scene)
        return;
    kObject *obj = findInTree(scene->getRootNode(), uuid);
    kObject *sib = findInTree(scene->getRootNode(), siblingUuid);
    if (!obj || !sib)
        return;
    if (obj->getParent() != sib->getParent())
        return;

    kObject *parent = obj->getParent();
    if (!parent)
        return;

    auto cmd = std::make_unique<ReparentCommand>();
    cmd->manager = this;
    cmd->objUuid = uuid;
    cmd->oldParent = parent;
    cmd->oldNextSibling = nextSiblingOf(obj);
    cmd->oldLocalPos = obj->getPosition();

    insertBefore(parent, obj, sib);

    cmd->newParent = parent;
    cmd->newNextSibling = nextSiblingOf(obj);
    cmd->newLocalPos = obj->getPosition();
    undoRedo.push(std::move(cmd));

    if (panelHierarchy)
        panelHierarchy->refreshList();
    dirtySceneOctrees();
    projectSaved = false;
    refreshWindowTitle();
}

kObject *Manager::findPrefabInstanceRoot(kObject *obj)
{
    for (kObject *p = obj; p != nullptr; p = p->getParent())
        if (!p->getPrefabRef().empty())
            return p;
    return nullptr;
}

bool Manager::createPrefabFromSelection()
{
    if (!projectOpened || !scene)
        return false;
    if (selectedObjects.empty())
        return false;

    // Resolve the selected objects in their original list order. The "last
    // selected" is the one held in `selectedObject` (if it's in the list),
    // matching how the rest of the editor treats the active selection.
    std::vector<kObject *> objs;
    for (const kString &uuid : selectedObjects)
    {
        kObject *o = findInTree(scene->getRootNode(), uuid);
        if (o)
            objs.push_back(o);
    }
    if (objs.empty())
        return false;

    kObject *lastSel = selectedObject ? selectedObject : objs.back();

    auto cmd = std::make_unique<CreatePrefabCommand>();
    cmd->manager = this;

    kObject *root = nullptr;
    bool createdEmpty = false;

    if (objs.size() == 1)
    {
        // Single selection — the object itself becomes the prefab root.
        root = objs[0];
    }
    else
    {
        // Multi-select: create an empty parent at the last-selected's position,
        // reparent every selected top-level object under it, save that as the
        // prefab.
        kObject *empty = new kObject();
        empty->setName(lastSel->getName().empty()
                           ? kString("PrefabGroup")
                           : (lastSel->getName() + "_Group"));
        scene->addObject(empty);
        empty->setPosition(lastSel->getPosition());

        cmd->createdEmpty = empty;
        cmd->createdEmptyParent = scene->getRootNode();
        cmd->createdEmptyPos = empty->getPosition();

        for (kObject *o : objs)
        {
            // Snapshot pre-move state so undo can restore parent + sibling +
            // full local transform exactly.
            CreatePrefabCommand::ChildMove m;
            m.objUuid = o->getUuid();
            m.oldParent = o->getParent();
            m.oldNextSibling = nextSiblingOf(o);
            m.oldLocalPos = o->getPosition();
            m.oldLocalRot = o->getRotation();
            m.oldLocalScale = o->getScale();

            // Reparent under the wrapper while preserving the world transform so
            // the grouped objects don't visually shift.
            o->setParentKeepTransform(empty);

            m.newLocalPos = o->getPosition();
            m.newLocalRot = o->getRotation();
            m.newLocalScale = o->getScale();
            cmd->childMoves.push_back(m);
        }
        root = empty;
        createdEmpty = true;
    }

    kString prefabName = root->getName().empty() ? kString("New Prefab") : root->getName();

    // Build the template JSON from the in-scene subtree, then walk it to
    // assign fresh template UUIDs while remembering the matching scene UUIDs
    // so we can stamp template_uuid back onto the in-scene objects.
    json templateJson = root->serialize();

    std::unordered_map<kString, kString> sceneToTemplate;
    std::function<void(json &)> assignTemplateUuids = [&](json &node)
    {
        kString sceneUuid = node.value("uuid", kString(""));
        kString tplUuid = generateUuid();
        node["uuid"] = tplUuid;
        // Strip prefab linkage from the template — only instances carry it.
        node.erase("prefab_ref");
        node.erase("template_uuid");
        if (!sceneUuid.empty())
            sceneToTemplate[sceneUuid] = tplUuid;
        if (node.contains("children") && node["children"].is_array())
            for (auto &c : node["children"])
                assignTemplateUuids(c);
    };
    assignTemplateUuids(templateJson);

    // Write the .prefab into the currently-browsed project folder, picking a
    // unique filename if one already exists.
    fs::path dir = getCurrentDirPath();
    fs::path filePath = dir / (prefabName + ".prefab");
    int counter = 1;
    while (fs::exists(filePath))
    {
        filePath = dir / (prefabName + " " + std::to_string(counter) + ".prefab");
        counter++;
    }

    kPrefab prefab;
    prefab.setUuid(generateUuid());
    prefab.setName(prefabName);
    prefab.setRootJson(templateJson);
    if (!prefab.saveToFile(filePath.string()))
    {
        // If we created a wrapper empty for multi-select but failed to save,
        // tear it down so the scene isn't left in a half-baked state.
        if (createdEmpty && root)
            scene->removeObject(root);
        return false;
    }

    // Stamp every in-scene node with the matching template_uuid so the subtree
    // becomes a live instance of the prefab we just created. Capture before/
    // after stamps so the command can revert them on undo.
    std::function<void(kObject *)> stampInstance = [&](kObject *node)
    {
        auto it = sceneToTemplate.find(node->getUuid());
        if (it != sceneToTemplate.end())
        {
            CreatePrefabCommand::StampChange s;
            s.objUuid = node->getUuid();
            s.oldPrefabRef = node->getPrefabRef();
            s.oldTemplateUuid = node->getTemplateUuid();
            s.newPrefabRef = ""; // root gets prefab_ref below; descendants stay empty
            s.newTemplateUuid = it->second;
            cmd->stamps.push_back(s);

            node->setTemplateUuid(it->second);
        }
        for (kObject *c : node->getChildren())
            stampInstance(c);
    };
    stampInstance(root);

    // The prefab_ref belongs only on the root. Patch the corresponding stamp
    // entry so the command reproduces this on redo.
    {
        CreatePrefabCommand::StampChange s;
        s.objUuid = root->getUuid();
        s.oldPrefabRef = root->getPrefabRef();
        s.oldTemplateUuid = root->getTemplateUuid(); // already set above
        s.newPrefabRef = prefab.getUuid();
        s.newTemplateUuid = root->getTemplateUuid();
        cmd->stamps.push_back(s);
        root->setPrefabRef(prefab.getUuid());
    }

    selectedObject = root;
    selectObject(root->getUuid(), true);

    if (panelHierarchy)
        panelHierarchy->refreshList();
    checkAssetChange();
    if (panelProject)
    {
        panelProject->triggerRefresh();
        panelProject->pendingSelectUuid = prefab.getUuid();
    }
    projectSaved = false;
    refreshWindowTitle();

    undoRedo.push(std::move(cmd));
    return true;
}

bool Manager::createPrefabFromObject(const kString& objectUuid, const fs::path& targetDir)
{
    if (!projectOpened || !world || objectUuid.empty())
        return false;

    // Search ALL scenes for the object — it may be in scene[1+].
    kObject *obj = nullptr;
    for (kScene *s : world->getScenes())
    {
        obj = findInTree(s->getRootNode(), objectUuid);
        if (obj)
            break;
    }
    if (!obj)
        return false;

    auto cmd = std::make_unique<CreatePrefabCommand>();
    cmd->manager = this;

    kString prefabName = obj->getName().empty() ? kString("New Prefab") : obj->getName();

    // Build the template JSON from the in-scene subtree.
    json templateJson = obj->serialize();

    std::unordered_map<kString, kString> sceneToTemplate;
    std::function<void(json &)> assignTemplateUuids = [&](json &node)
    {
        kString sceneUuid = node.value("uuid", kString(""));
        kString tplUuid = generateUuid();
        node["uuid"] = tplUuid;
        // Strip prefab linkage from the template — only instances carry it.
        node.erase("prefab_ref");
        node.erase("template_uuid");
        if (!sceneUuid.empty())
            sceneToTemplate[sceneUuid] = tplUuid;
        if (node.contains("children") && node["children"].is_array())
            for (auto &c : node["children"])
                assignTemplateUuids(c);
    };
    assignTemplateUuids(templateJson);

    // Write the .prefab into the target directory.
    fs::path filePath = targetDir / (prefabName + ".prefab");
    int counter = 1;
    while (fs::exists(filePath))
    {
        filePath = targetDir / (prefabName + " " + std::to_string(counter) + ".prefab");
        counter++;
    }

    kPrefab prefab;
    prefab.setUuid(generateUuid());
    prefab.setName(prefabName);
    prefab.setRootJson(templateJson);
    if (!prefab.saveToFile(filePath.string()))
        return false;

    // Stamp every in-scene node with template_uuid and set prefab_ref on root.
    // Record old values first so the undo command can restore them.
    std::function<void(kObject *)> stampInstance = [&](kObject *node)
    {
        auto it = sceneToTemplate.find(node->getUuid());
        if (it != sceneToTemplate.end())
        {
            CreatePrefabCommand::StampChange s;
            s.objUuid = node->getUuid();
            s.oldPrefabRef = node->getPrefabRef();
            s.oldTemplateUuid = node->getTemplateUuid();
            s.newPrefabRef = ""; // only root gets prefab_ref below
            s.newTemplateUuid = it->second;
            cmd->stamps.push_back(s);

            node->setTemplateUuid(it->second);
        }
        for (kObject *c : node->getChildren())
            stampInstance(c);
    };
    stampInstance(obj);

    // The prefab_ref belongs only on the root. Patch the corresponding stamp
    // entry so the command reproduces this on redo.
    {
        CreatePrefabCommand::StampChange s;
        s.objUuid = obj->getUuid();
        s.oldPrefabRef = obj->getPrefabRef();
        s.oldTemplateUuid = obj->getTemplateUuid(); // already set above
        s.newPrefabRef = prefab.getUuid();
        s.newTemplateUuid = obj->getTemplateUuid();
        cmd->stamps.push_back(s);
        obj->setPrefabRef(prefab.getUuid());
    }

    selectedObject = obj;
    selectObject(obj->getUuid(), true);

    if (panelHierarchy)
        panelHierarchy->refreshList();
    checkAssetChange();
    if (panelProject)
    {
        panelProject->triggerRefresh();
        panelProject->pendingSelectUuid = prefab.getUuid();
    }
    projectSaved = false;
    refreshWindowTitle();

    undoRedo.push(std::move(cmd));
    return true;
}

// ---------------------------------------------------------------------------
// Preview world management
// ---------------------------------------------------------------------------

void Manager::setParticlePreviewEnabled(bool enabled)
{
    if (!enabled)
    {
        particlePreviewActive = false;
        if (previewWorld)
            previewWorld->stopParticles();
        previewParticleObject = nullptr;
        previewParticlesReady = false;
        previewParticleRevision = 0;
        return;
    }

    if (!previewWorld)
        initPreviewWorld();
    if (!previewWorld || !previewCamera)
        return;

    if (particlePreviewActive)
        return;

    kScene *previewScene = previewWorld->getScenes().empty()
                               ? nullptr
                               : previewWorld->getScenes()[0];
    if (!previewScene)
        return;

    previewWorld->stopParticles();
    previewParticleObject = nullptr;
    previewParticlesReady = false;
    previewParticleRevision = 0;
    {
        auto objs = previewScene->getObjects(); // copy — removeObject mutates
        for (kObject *o : objs)
            previewScene->removeObject(o);
    }

    previewCamPitch = 24.09f;
    previewCamYaw = 26.57f;
    previewCamDist = 5.0f;
    previewCamPivot = kVec3(0.0f);
    previewCamDragging = false;

    framePreviewCamera();
    particlePreviewActive = true;
}

void Manager::setEditorMode(EditorMode mode, const kString &assetPath, const kString &assetType)
{
    // Switching to GameWorld — no preview world needed.
    if (mode == EditorMode::GameWorld)
    {
        if (previewWorld)
            previewWorld->stopParticles();
        previewParticleObject = nullptr;
        previewParticlesReady = false;
        previewParticleRevision = 0;
        particlePreviewActive = false;
        activeMode = EditorMode::GameWorld;
        previewAssetPath.clear();
        previewAssetType.clear();
        return;
    }

    // Switching to a preview mode — ensure the preview world exists.
    if (!previewWorld)
        initPreviewWorld();
    if (!previewWorld || !previewCamera)
        return;

    kScene *previewScene = previewWorld->getScenes().empty()
                               ? nullptr
                               : previewWorld->getScenes()[0];
    if (!previewScene)
        return;

    // Clear previous preview contents (and any live particle emitters).
    previewWorld->stopParticles();
    previewParticleObject = nullptr;
    previewParticlesReady = false;
    previewParticleRevision = 0;
    {
        auto objs = previewScene->getObjects(); // copy — removeObject mutates
        for (kObject *o : objs)
            previewScene->removeObject(o);
    }

    activeMode = mode;
    previewAssetPath = assetPath;
    previewAssetType = assetType;

    // Reset camera to default 3/4 angle — framePreviewCamera() will reposition.
    previewCamPitch = 24.09f;
    previewCamYaw = 26.57f;
    previewCamDist = 5.0f;
    previewCamPivot = kVec3(0.0f);
    previewCamDragging = false;

    // Load the asset into the preview scene based on type.
    if (assetType == ".prefab" && !assetPath.empty())
    {
        kPrefab prefab;
        if (prefab.loadFromFile(assetPath))
        {
            // Spawn the prefab's root hierarchy into the preview scene.
            std::function<kObject *(const json &, kObject *)> spawnNode =
                [&](const json &j, kObject *parent) -> kObject *
            {
                if (!j.is_object())
                    return nullptr;
                kObject *obj = new kObject();
                obj->setName(j.value("name", kString("Object")));
                kVec3 pos(j.value("px", 0.0f), j.value("py", 0.0f), j.value("pz", 0.0f));
                obj->setPosition(pos);
                // Apply a default material so the preview renders visibly.
                if (parent)
                    obj->setParent(parent);
                else
                    previewScene->addObject(obj);
                if (j.contains("children") && j["children"].is_array())
                    for (auto &c : j["children"])
                        spawnNode(c, obj);
                return obj;
            };
            spawnNode(prefab.getRootJson(), nullptr);
        }
    }
    else if (assetType == ".particle" && !assetPath.empty())
    {
        // The particle editor streams its live emitters into the preview world
        // via updateParticlePreview(); no static placeholder is required.
    }

    // Frame the camera to the loaded content.
    framePreviewCamera();
}

void Manager::initPreviewWorld()
{
    if (previewWorld)
        return;

    previewWorld = createWorld(createAssetManager());
    kScene *previewScene = previewWorld->createScene("Preview");

    // Same default sky as the prefab and editor preview windows. The sky is
    // built with the main asset manager (the preview world shares the editor's
    // GL context), so it matches the other preview views.
    applyDefaultSkybox(previewScene);

    // A dedicated grid scene is rendered on top of the preview world, just
    // like the World panel's editor scene.
    previewGridScene = previewWorld->createScene("_PreviewGridScene_");
    previewGridScene->setFrustumCullingEnabled(false);
    {
        kMesh *gridMesh = kMeshGenerator::generatePlane();
        gridMesh->setPosition(kVec3(0.0f, -0.01f, 0.0f));
        gridMesh->setName("Grid");
        previewGridScene->addMesh(gridMesh);

        kAssetManager *previewAssets = previewWorld->getAssetManager();
        if (previewAssets)
        {
            kShader *gridShader = previewAssets->loadGlslFromResource("SHADER_GRID");
            if (gridShader)
            {
                kMaterial *gridMat = previewAssets->createMaterial(gridShader);
                gridMat->setTransparent(kTransparentType::TRANSP_TYPE_BLEND);
                gridMat->setSingleSided(false);
                gridMesh->setMaterial(gridMat);
            }
        }
    }

    // Default sun light
    kLight *sun = previewScene->addSunLight(
        kVec3(0.0f, 5.0f, 0.0f),
        kVec3(-0.5f, -1.0f, -0.5f),
        kVec3(1.0f, 1.0f, 1.0f),
        kVec3(1.0f, 1.0f, 1.0f));
    sun->setPower(1.5f);

    previewScene->setAmbientLightColor(kVec3(0.15f, 0.15f, 0.15f));
    previewScene->setShadowsEnabled(true);

    // Preview camera — orbit-style, positioned by framePreviewCamera().
    previewCamera = new kCamera(nullptr, kCameraType::CAMERA_TYPE_LOCKED);
    previewCamera->setFOV(45.0f);
    previewCamera->setNearClip(0.1f);
    previewCamera->setFarClip(1000.0f);
}

void Manager::destroyPreviewWorld()
{
    delete previewCamera;
    previewCamera = nullptr;
    delete previewWorld;
    previewWorld = nullptr;
    previewGridScene = nullptr;
    previewParticleObject = nullptr;
    previewParticlesReady = false;
    previewParticleRevision = 0;
    particlePreviewActive = false;
    previewAssetPath.clear();
    previewAssetType.clear();
}

void Manager::restartParticlePreview()
{
    if (!particlePreviewActive || !previewWorld)
        return;
    if (!previewParticlesReady)
        return; // updateParticlePreview() will (re)build on the next frame.
    if (kParticleManager *pm = previewWorld->getParticleManager())
        pm->restart();
}

void Manager::updateParticlePreview(float deltaTime)
{
    if (!particlePreviewActive || !previewWorld || !panelParticle)
        return;

    const uint64_t rev = panelParticle->getRevision();
    if (!previewParticlesReady || rev != previewParticleRevision)
    {
        previewParticleRevision = rev;

        kScene *previewScene = previewWorld->getScenes().empty()
                                   ? nullptr
                                   : previewWorld->getScenes()[0];
        if (!previewScene)
            return;

        if (!previewParticleObject)
        {
            previewParticleObject = new kObject();
            previewParticleObject->setName("Particle Preview");
            previewScene->addObject(previewParticleObject);
        }

        // Replace the preview object's emitters with the current document.
        std::vector<kParticle> emitters = panelParticle->buildRuntimeEmitters();
        auto &parts = previewParticleObject->getParticles();
        parts.clear();
        for (kParticle &p : emitters)
            previewParticleObject->addParticle(p);

        if (kParticleManager *pm = previewWorld->getParticleManager())
            pm->setAssetBasePath(projectPath.string());

        previewWorld->stopParticles();
        previewWorld->startParticles();
        previewParticlesReady = true;
    }

    if (kParticleManager *pm = previewWorld->getParticleManager())
        pm->setPaused(!panelParticle->isPreviewPlaying());
    if (panelParticle->isPreviewPlaying())
        previewWorld->updateParticles(deltaTime);
}

void Manager::framePreviewCamera()
{
    if (!previewWorld || !previewCamera)
        return;

    kScene *previewScene = previewWorld->getScenes().empty()
                               ? nullptr
                               : previewWorld->getScenes()[0];
    if (!previewScene)
        return;

    // Compute combined AABB of all objects in the preview scene.
    kAABB combined;
    const auto &objects = previewScene->getObjects();
    for (kObject *obj : objects)
    {
        kMesh *mesh = dynamic_cast<kMesh *>(obj);
        if (mesh)
        {
            kAABB b = mesh->getWorldAABB();
            if (b.isValid())
            {
                combined.expandBy(b.min);
                combined.expandBy(b.max);
            }
        }
        else
        {
            // For non-mesh objects, expand around their world position.
            kVec3 p = obj->getGlobalPosition();
            combined.expandBy(p);
        }
    }

    if (combined.isValid())
    {
        previewCamPivot = combined.center();
        kVec3 he = combined.halfExtents();
        float radius = glm::length(he);
        if (radius < 0.001f)
            radius = 1.0f;
        previewCamDist = (radius / glm::tan(glm::radians(45.0f * 0.5f))) * 1.3f;
        if (previewCamDist < 1.0f)
            previewCamDist = 1.0f;
    }
    else
    {
        previewCamPivot = kVec3(0.0f);
        previewCamDist = 5.0f;
    }

    // Apply the orbit position.
    float pr = glm::radians(previewCamPitch);
    float yr = glm::radians(previewCamYaw);
    kVec3 camDir(std::cos(pr) * std::sin(yr),
                 std::sin(pr),
                 std::cos(pr) * std::cos(yr));
    previewCamera->setPosition(previewCamPivot + camDir * previewCamDist);
    previewCamera->setLookAt(previewCamPivot);
}

bool Manager::applyPrefabInstance(kObject *instanceRoot)
{
    if (!instanceRoot || instanceRoot->getPrefabRef().empty())
        return false;

    fs::path prefabPath;
    {
        kString refUuid = instanceRoot->getPrefabRef();
        for (const auto &p : fs::recursive_directory_iterator(projectPath / "Assets"))
        {
            if (!p.is_regular_file())
                continue;
            if (p.path().extension() != ".prefab")
                continue;
            kPrefab tmp;
            if (tmp.loadFromFile(p.path().string()) && tmp.getUuid() == refUuid)
            {
                prefabPath = p.path();
                break;
            }
        }
    }
    if (prefabPath.empty())
        return false;

    kPrefab prefab;
    if (!prefab.loadFromFile(prefabPath.string()))
        return false;

    // Serialize the in-scene subtree, then convert it into a template by
    // rewriting every node's UUID. Existing template_uuid values are preserved
    // so old-template nodes keep their identity; new nodes added in-instance
    // get fresh template UUIDs assigned now.
    json instanceJson = instanceRoot->serialize();

    // The instance root's transform is its world placement; keep the prefab
    // template's own root transform. Descendant transforms (part of the prefab
    // definition) are applied as edited.
    {
        const json &templateRoot = prefab.getRootJson();
        for (const char *k : {"position", "rotation", "scale"})
            if (templateRoot.contains(k))
                instanceJson[k] = templateRoot[k];
    }

    std::function<void(json &)> toTemplate = [&](json &node)
    {
        kString existingTpl = node.value("template_uuid", kString(""));
        // Preserve the existing template UUID when available; otherwise
        // fall back to the current uuid so the template root identity
        // survives across repeated Apply operations.
        kString newUuid = existingTpl.empty()
                              ? node.value("uuid", generateUuid())
                              : existingTpl;
        node["uuid"] = newUuid;
        node.erase("prefab_ref");
        node.erase("template_uuid");
        if (node.contains("children") && node["children"].is_array())
            for (auto &c : node["children"])
                toTemplate(c);
    };
    toTemplate(instanceJson);

    prefab.setRootJson(instanceJson);
    if (!prefab.saveToFile(prefabPath.string()))
        return false;

    // Re-stamp the in-scene subtree with template_uuids that match the freshly
    // written template, so further "Apply" calls don't keep churning UUIDs.
    std::function<void(json &, kObject *)> stamp = [&](json &node, kObject *obj)
    {
        if (!obj)
            return;
        obj->setTemplateUuid(node.value("uuid", kString("")));
        if (!node.contains("children") || !node["children"].is_array())
            return;
        auto kids = obj->getChildren();
        for (size_t i = 0; i < kids.size() && i < node["children"].size(); ++i)
            stamp(node["children"][i], kids[i]);
    };
    stamp(instanceJson, instanceRoot);

    return true;
}

void Manager::refreshAllPrefabInstances(const kString &prefabUuid)
{
    if (!world || prefabUuid.empty())
        return;

    // Locate the .prefab file by UUID and load the (latest) template.
    fs::path prefabPath;
    for (const auto &p : fs::recursive_directory_iterator(projectPath / "Assets"))
    {
        if (!p.is_regular_file())
            continue;
        if (p.path().extension() != ".prefab")
            continue;
        kPrefab tmp;
        if (tmp.loadFromFile(p.path().string()) && tmp.getUuid() == prefabUuid)
        {
            prefabPath = p.path();
            break;
        }
    }
    if (prefabPath.empty())
        return;

    kPrefab prefab;
    if (!prefab.loadFromFile(prefabPath.string()))
        return;

    // ---------------------------------------------------------------------
    // Phase 1 — snapshot every live instance of this prefab.
    //
    // We capture enough state per instance to recreate it identically once
    // the old subtree has been destroyed: the original root UUID, world
    // transform, parent + sibling placement, name/active flags, the full
    // template_uuid → scene_uuid map for every node in the subtree (so
    // descendants keep their scene UUIDs across refresh), plus selection
    // info covering both the root and any descendant.
    // ---------------------------------------------------------------------
    struct InstanceState
    {
        kScene *scene = nullptr;
        kObject *root = nullptr; // valid only during snapshot
        kString rootUuid;
        kObject *parent = nullptr;
        kObject *nextSibling = nullptr;
        kVec3 pos = kVec3(0);
        kQuat rot = kQuat();
        kVec3 scl = kVec3(1);
        kString name;
        bool active = true;
        bool wasInSelectedList = false;
        bool wasSelectedObject = false; // root was the active selection
        kString selectedDescendantUuid; // selectedObject was a descendant; empty otherwise

        // template_uuid → old scene_uuid for every node in the subtree, root
        // included. Used to re-stamp UUIDs on the rebuilt instance JSON so
        // existing references (selectedObjects, scripts, etc.) keep working.
        std::unordered_map<kString, kString> templateToScene;
    };
    std::vector<InstanceState> instances;

    std::function<void(kScene *, kObject *)> collect = [&](kScene *s, kObject *node)
    {
        if (!node->getPrefabRef().empty() && node->getPrefabRef() == prefabUuid)
        {
            InstanceState st;
            st.scene = s;
            st.root = node;
            st.rootUuid = node->getUuid();
            st.parent = node->getParent();
            st.nextSibling = nextSiblingOf(node);
            st.pos = node->getPosition();
            st.rot = node->getRotation();
            st.scl = node->getScale();
            st.name = node->getName();
            st.active = node->getActive();
            st.wasInSelectedList = std::find(selectedObjects.begin(),
                                             selectedObjects.end(),
                                             st.rootUuid) != selectedObjects.end();
            st.wasSelectedObject = (selectedObject == node);

            // Walk the whole subtree to (a) record template→scene mappings
            // and (b) detect if the active selection points at any descendant.
            std::function<void(kObject *)> walk = [&](kObject *n)
            {
                if (!n->getTemplateUuid().empty())
                    st.templateToScene[n->getTemplateUuid()] = n->getUuid();
                if (selectedObject == n && !st.wasSelectedObject)
                    st.selectedDescendantUuid = n->getUuid();
                for (kObject *c : n->getChildren())
                    walk(c);
            };
            walk(node);

            instances.push_back(st);
            return; // don't descend into the prefab's own subtree
        }
        for (kObject *c : node->getChildren())
            collect(s, c);
    };

    for (kScene *s : world->getScenes())
        if (s && s->getRootNode())
            collect(s, s->getRootNode());

    if (instances.empty())
        return;

    kAssetManager *am = getAssetManager();
    kScene *savedScene = scene;

    // Selection pointer may dangle once we delete subtrees; clear it now and
    // re-point at the new root or new descendant in Phase 3.
    bool anySelectedRefreshed = false;
    for (const auto &i : instances)
        if (i.wasSelectedObject || !i.selectedDescendantUuid.empty())
            anySelectedRefreshed = true;
    if (anySelectedRefreshed)
        selectedObject = nullptr;

    // ---------------------------------------------------------------------
    // Phase 2 — destroy each old subtree, build a fresh one from the
    // template, re-stamp the captured UUIDs, restore properties.
    // ---------------------------------------------------------------------
    for (auto &i : instances)
    {
        i.root->detachFromParent();
        deleteObjectRecursive(i.root);
        i.root = nullptr;

        // Fresh JSON: instantiateJson writes template_uuid + a fresh scene
        // uuid on every node. We then walk that JSON and, for each node
        // whose template_uuid is in our map, override its uuid with the
        // captured scene uuid. Nodes that weren't in the old instance
        // (template additions) keep their fresh uuids.
        json instanceJson = kPrefab::instantiateJson(prefab.getRootJson());

        std::function<void(json &)> applyUuidMap = [&](json &n)
        {
            if (n.contains("template_uuid") && n["template_uuid"].is_string())
            {
                kString tplUuid = n["template_uuid"].get<std::string>();
                auto it = i.templateToScene.find(tplUuid);
                if (it != i.templateToScene.end())
                    n["uuid"] = it->second;
            }
            if (n.contains("children") && n["children"].is_array())
                for (auto &c : n["children"])
                    applyUuidMap(c);
        };
        applyUuidMap(instanceJson);

        // Defensive root override — covers the rare case where the old root
        // had no template_uuid (e.g. it was hand-built rather than spawned
        // by instantiatePrefabInScene).
        instanceJson["uuid"] = i.rootUuid;

        scene = i.scene;
        kObject *newRoot = loadObjectFromJson(instanceJson, i.scene, world,
                                              am, projectPath, editorCamera, nullptr);
        scene = savedScene;
        if (!newRoot)
            continue;

        // Re-stamp linkage and captured properties on the root.
        newRoot->setPrefabRef(prefabUuid);
        if (!i.name.empty())
            newRoot->setName(i.name);
        newRoot->setActive(i.active);
        // Use force-setters so the transform is always restored, even when
        // the object is marked as static (the static guard only blocks
        // runtime modifications — deserialization must always succeed).
        newRoot->setPositionForced(i.pos);
        newRoot->setRotationForced(i.rot);
        newRoot->setScaleForced(i.scl);

        // Restore parent + sibling placement.
        if (i.parent && i.parent != i.scene->getRootNode())
            insertBefore(i.parent, newRoot, i.nextSibling);
        else if (i.nextSibling)
            insertBefore(i.scene->getRootNode(), newRoot, i.nextSibling);

        // ---- Phase 3 — re-resolve selection pointer + list ----
        if (i.wasSelectedObject)
        {
            selectedObject = newRoot;
        }
        else if (!i.selectedDescendantUuid.empty())
        {
            // Descendant selection: walk the new subtree to find the node
            // that now carries the preserved scene UUID.
            std::function<kObject *(kObject *)> findUuid =
                [&](kObject *n) -> kObject *
            {
                if (!n)
                    return nullptr;
                if (n->getUuid() == i.selectedDescendantUuid)
                    return n;
                for (kObject *c : n->getChildren())
                    if (kObject *f = findUuid(c))
                        return f;
                return nullptr;
            };
            if (kObject *found = findUuid(newRoot))
                selectedObject = found;
        }

        // Defensive: the root UUID should still be in selectedObjects (we
        // never removed it), but re-add if it slipped out.
        if (i.wasInSelectedList &&
            std::find(selectedObjects.begin(), selectedObjects.end(),
                      i.rootUuid) == selectedObjects.end())
        {
            selectedObjects.push_back(i.rootUuid);
        }
    }

    // The instances above were rebuilt from raw JSON (loadObjectFromJson only
    // restores the default material and the stored material_uuid reference).
    // Rebuild the assigned .mat materials now so refreshing a prefab doesn't
    // leave its instances in the world/game view with the default material.
    reapplyStoredMaterialsInWorld(world);

    if (panelHierarchy)
        panelHierarchy->refreshList();
    projectSaved = false;
    refreshWindowTitle();
}

void Manager::unpackPrefabInstance(kObject *instanceRoot)
{
    if (!instanceRoot)
        return;

    auto cmd = std::make_unique<UnpackPrefabCommand>();
    cmd->manager = this;

    std::function<void(kObject *)> walk = [&](kObject *node)
    {
        UnpackPrefabCommand::Entry e;
        e.objUuid = node->getUuid();
        e.prefabRef = node->getPrefabRef();
        e.templateUuid = node->getTemplateUuid();
        cmd->entries.push_back(e);

        node->setPrefabRef("");
        node->setTemplateUuid("");
        for (kObject *c : node->getChildren())
            walk(c);
    };
    walk(instanceRoot);

    if (panelHierarchy)
        panelHierarchy->refreshList();
    projectSaved = false;
    refreshWindowTitle();

    undoRedo.push(std::move(cmd));
}

// ---------------------------------------------------------------------------
// Prefab dirty checking and revert
// ---------------------------------------------------------------------------

// Recursively compares a prefab template node with the corresponding live
// instance node. Linkage/identity keys (uuid, prefab_ref, template_uuid) and
// camera-derived keys are ignored. When `ignoreTransform` is set (the instance
// root), position/rotation/scale are skipped too: the root transform is the
// instance's world placement, not a prefab property. Descendant transforms are
// part of the prefab definition and are always compared.
/** @brief True when two serialized x/y/z vectors agree within @p tolerance. */
static bool jsonVec3NearlyEqual(const nlohmann::json &a, const nlohmann::json &b, float tolerance)
{
    if (!a.is_object() || !b.is_object())
        return false;
    return std::fabs(a.value("x", 0.0f) - b.value("x", 0.0f)) <= tolerance &&
           std::fabs(a.value("y", 0.0f) - b.value("y", 0.0f)) <= tolerance &&
           std::fabs(a.value("z", 0.0f) - b.value("z", 0.0f)) <= tolerance;
}

/** @brief True when two serialized Euler triples (degrees) represent the same
 *  orientation. The same quaternion (or its negation) is the same rotation, so
 *  e.g. -180 and +180 degrees compare equal. */
static bool jsonRotationEquivalent(const nlohmann::json &a, const nlohmann::json &b)
{
    if (!a.is_object() || !b.is_object())
        return false;
    kQuat qa = kQuat(glm::radians(kVec3(a.value("x", 0.0f), a.value("y", 0.0f), a.value("z", 0.0f))));
    kQuat qb = kQuat(glm::radians(kVec3(b.value("x", 0.0f), b.value("y", 0.0f), b.value("z", 0.0f))));
    qa = glm::normalize(qa);
    qb = glm::normalize(qb);
    return std::fabs(glm::dot(qa, qb)) > 0.9999f;
}
static bool prefabJsonEquals(const nlohmann::json &a, const nlohmann::json &b, bool ignoreTransform)
{
    // The parser stores positive integers as unsigned while freshly serialized
    // JSON uses signed integers / floats; compare numbers by value so such
    // representation differences do not look like prefab overrides.
    if (a.is_number() && b.is_number())
    {
        const double da = a.get<double>();
        const double db = b.get<double>();
        return std::fabs(da - db) <= 1e-6 * std::max(1.0, std::fabs(da));
    }

    if (a.type() != b.type())
    {
        // Treat null / missing vs empty array as equivalent — older prefab
        // templates may omit keys that newer serialization emits as [].
        if ((a.is_array() && a.empty() && (b.is_null() || b.type() == nlohmann::json::value_t::discarded)) ||
            (b.is_array() && b.empty() && (a.is_null() || a.type() == nlohmann::json::value_t::discarded)))
            return true;
        return false;
    }

    auto isIgnored = [&](const std::string &key) -> bool
    {
        if (key == "uuid" || key == "prefab_ref" || key == "template_uuid" ||
            key == "look_at" || key == "up_axis" ||
            key == "aspect_ratio" || key == "scene_uuid")
            return true;
        if (ignoreTransform && (key == "position" || key == "rotation" || key == "scale"))
            return true;
        return false;
    };

    if (a.is_object())
    {
        // Collect all keys from both objects.
        std::set<std::string> keys;
        for (auto it = a.begin(); it != a.end(); ++it)
        {
            if (isIgnored(it.key()))
                continue;
            keys.insert(it.key());
        }
        for (auto it = b.begin(); it != b.end(); ++it)
        {
            if (isIgnored(it.key()))
                continue;
            keys.insert(it.key());
        }
        for (const std::string &k : keys)
        {
            bool aHas = a.contains(k);
            bool bHas = b.contains(k);
            // Treat a missing key as equivalent to an empty array — older
            // prefab templates may omit keys (script, audio_sources,
            // audio_listeners, particle) that newer serialization emits as [].
            if (!aHas && bHas && b[k].is_array() && b[k].empty())
                continue;
            if (!bHas && aHas && a[k].is_array() && a[k].empty())
                continue;
            if (!aHas || !bHas)
                return false;

            // Transform values are compared numerically: float round-trips and
            // equivalent Euler triples (e.g. -180 vs +180) must not look like
            // edits.
            if ((k == "position" || k == "rotation" || k == "scale") &&
                a[k].is_object() && b[k].is_object())
            {
                if (k == "rotation")
                {
                    if (!jsonRotationEquivalent(a[k], b[k]))
                        return false;
                }
                else if (!jsonVec3NearlyEqual(a[k], b[k], 1e-3f))
                {
                    return false;
                }
                continue;
            }

            // Descendant transforms belong to the prefab even when the root
            // transform (the instance placement) is ignored.
            bool childIgnoreTransform = (k == "children") ? false : ignoreTransform;
            if (!prefabJsonEquals(a[k], b[k], childIgnoreTransform))
                return false;
        }
        return true;
    }
    else if (a.is_array())
    {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (!prefabJsonEquals(a[i], b[i], ignoreTransform))
                return false;
        return true;
    }
    else
    {
        return a == b;
    }
}
bool Manager::isPrefabDirty(kObject *instanceRoot)
{
    if (!instanceRoot || instanceRoot->getPrefabRef().empty())
        return false;

    kString prefabUuid = instanceRoot->getPrefabRef();

    // Load or retrieve the cached prefab template JSON.
    nlohmann::json templateRoot;
    {
        auto it = prefabTemplateCache.find(prefabUuid);
        if (it != prefabTemplateCache.end())
        {
            templateRoot = it->second;
        }
        else
        {
            // Locate and load the .prefab file by UUID.
            fs::path prefabPath;
            for (const auto &p : fs::recursive_directory_iterator(projectPath / "Assets"))
            {
                if (!p.is_regular_file())
                    continue;
                if (p.path().extension() != ".prefab")
                    continue;
                kPrefab tmp;
                if (tmp.loadFromFile(p.path().string()) && tmp.getUuid() == prefabUuid)
                {
                    prefabPath = p.path();
                    break;
                }
            }
            if (prefabPath.empty())
                return false;

            kPrefab prefab;
            if (!prefab.loadFromFile(prefabPath.string()))
                return false;

            templateRoot = prefab.getRootJson();
            prefabTemplateCache[prefabUuid] = templateRoot;
        }
    }

    // Serialize the current instance subtree.
    nlohmann::json instanceJson = instanceRoot->serialize();

    // Compare; the instance root transform is placement and is ignored, while
    // descendant transforms and all properties/sections are compared.
    return !prefabJsonEquals(templateRoot, instanceJson, /*ignoreTransform*/ true);
}

void Manager::revertPrefabInstance(kObject *instanceRoot)
{
    if (!instanceRoot || instanceRoot->getPrefabRef().empty())
        return;

    kString prefabUuid = instanceRoot->getPrefabRef();
    kString rootUuid   = instanceRoot->getUuid();

    // Locate and load the .prefab file.
    fs::path prefabPath;
    for (const auto &p : fs::recursive_directory_iterator(projectPath / "Assets"))
    {
        if (!p.is_regular_file())
            continue;
        if (p.path().extension() != ".prefab")
            continue;
        kPrefab tmp;
        if (tmp.loadFromFile(p.path().string()) && tmp.getUuid() == prefabUuid)
        {
            prefabPath = p.path();
            break;
        }
    }
    if (prefabPath.empty())
        return;

    kPrefab prefab;
    if (!prefab.loadFromFile(prefabPath.string()))
        return;

    // Find which scene this instance lives in.
    kScene *instanceScene = nullptr;
    for (kScene *s : world->getScenes())
    {
        if (findInTree(s->getRootNode(), rootUuid))
        {
            instanceScene = s;
            break;
        }
    }
    if (!instanceScene)
        return;

    // --- Capture the BEFORE state (full serialized JSON snapshot) ---
    json beforeJson = instanceRoot->serialize();

    // Per-instance properties that survive the revert.
    kObject *parent      = instanceRoot->getParent();
    kObject *nextSibling = nextSiblingOf(instanceRoot);
    kVec3    pos         = instanceRoot->getPosition();
    kQuat    rot         = instanceRoot->getRotation();
    kVec3    scl         = instanceRoot->getScale();
    kString  name        = instanceRoot->getName();
    bool     active      = instanceRoot->getActive();

    // Selection state before revert.
    bool    wasSelected = (selectedObject == instanceRoot);
    bool    wasInList   = std::find(selectedObjects.begin(), selectedObjects.end(),
                                    rootUuid) != selectedObjects.end();
    kString selectedDescendantUuid;
    if (!wasSelected)
    {
        std::function<void(kObject *)> findSel = [&](kObject *n)
        {
            if (n == selectedObject)
                selectedDescendantUuid = n->getUuid();
            for (kObject *c : n->getChildren())
                findSel(c);
        };
        findSel(instanceRoot);
    }

    // --- Build the new (clean) subtree from the prefab template ---
    kScene *savedScene = scene;
    scene = instanceScene;

    instanceRoot->detachFromParent();
    deleteObjectRecursive(instanceRoot);

    // Build fresh JSON with new UUIDs, then re-stamp preserved scene UUIDs.
    json rebuiltJson = kPrefab::instantiateJson(prefab.getRootJson());

    // Recursive helper: find a scene UUID in the before-snapshot that matches
    // a given template_uuid. Uses std::function to allow recursion.
    std::function<kString(const json &, const kString &)> findSceneUuid;
    findSceneUuid = [&](const json &haystack, const kString &tplUuid) -> kString
    {
        if (!haystack.is_object()) return {};
        if (haystack.value("template_uuid", kString("")) == tplUuid)
            return haystack.value("uuid", kString(""));
        if (haystack.contains("children") && haystack["children"].is_array())
            for (const auto &c : haystack["children"])
                if (kString found = findSceneUuid(c, tplUuid); !found.empty())
                    return found;
        return {};
    };

    // Walk the rebuilt JSON and remap UUIDs to match the old scene UUIDs
    // wherever the template_uuid matches.
    std::function<void(json &)> remapUuids = [&](json &n)
    {
        if (n.contains("template_uuid") && n["template_uuid"].is_string())
        {
            kString sceneUuid = findSceneUuid(beforeJson, n["template_uuid"].get<kString>());
            if (!sceneUuid.empty())
                n["uuid"] = sceneUuid;
        }
        if (n.contains("children") && n["children"].is_array())
            for (auto &c : n["children"])
                remapUuids(c);
    };
    remapUuids(rebuiltJson);
    rebuiltJson["uuid"] = rootUuid; // preserve root UUID

    kAssetManager *am = getAssetManager();
    kObject *newRoot = loadObjectFromJson(rebuiltJson, instanceScene, world,
                                           am, projectPath, editorCamera, nullptr);
    scene = savedScene;
    if (!newRoot)
        return;

    // Apply per-instance properties that survive the revert.
    newRoot->setPrefabRef(prefabUuid);
    if (!name.empty())
        newRoot->setName(name);
    newRoot->setActive(active);
    // Use force-setters so the transform is always restored, even when
    // the object is marked as static.
    newRoot->setPositionForced(pos);
    newRoot->setRotationForced(rot);
    newRoot->setScaleForced(scl);

    // Restore parent + sibling placement.
    kObject *sceneRoot = instanceScene->getRootNode();
    if (parent && parent != sceneRoot)
        insertBefore(parent, newRoot, nextSibling);
    else if (nextSibling)
        insertBefore(sceneRoot, newRoot, nextSibling);

    // Restore selection.
    if (wasSelected)
        selectedObject = newRoot;
    else if (!selectedDescendantUuid.empty())
    {
        std::function<kObject *(kObject *)> findUuid = [&](kObject *n) -> kObject *
        {
            if (!n) return nullptr;
            if (n->getUuid() == selectedDescendantUuid) return n;
            for (kObject *c : n->getChildren())
                if (kObject *f = findUuid(c)) return f;
            return nullptr;
        };
        if (kObject *found = findUuid(newRoot))
            selectedObject = found;
    }
    if (wasInList && std::find(selectedObjects.begin(), selectedObjects.end(),
                                rootUuid) == selectedObjects.end())
        selectedObjects.push_back(rootUuid);

    // --- Capture the AFTER state ---
    json afterJson = newRoot->serialize();

    // --- Push an undoable command ---
    undoRedo.push(std::make_unique<PropertyCommand>(
        [this, beforeJson, rootUuid, instanceScene,
         parent, nextSibling, pos, rot, scl, name, active, prefabUuid,
         wasSelected, wasInList, selectedDescendantUuid]()
        {
            replacePrefabSubtree(rootUuid, beforeJson, instanceScene,
                                 parent, nextSibling,
                                 pos, rot, scl, name, active, prefabUuid,
                                 wasSelected, wasInList, selectedDescendantUuid);
        },
        [this, afterJson, rootUuid, instanceScene,
         parent, nextSibling, pos, rot, scl, name, active, prefabUuid,
         wasSelected, wasInList, selectedDescendantUuid]()
        {
            replacePrefabSubtree(rootUuid, afterJson, instanceScene,
                                 parent, nextSibling,
                                 pos, rot, scl, name, active, prefabUuid,
                                 wasSelected, wasInList, selectedDescendantUuid);
        }));

    projectSaved = false;
    refreshWindowTitle();
}

void Manager::replacePrefabSubtree(const kString &rootUuid,
                                   const nlohmann::json &stateJson,
                                   kScene *targetScene,
                                   kObject *parent, kObject *nextSibling,
                                   const kVec3 &pos, const kQuat &rot, const kVec3 &scl,
                                   const kString &name, bool active,
                                   const kString &prefabUuid,
                                   bool restoreSelection, bool restoreInList,
                                   const kString &selectedDescendantUuid)
{
    if (!targetScene || rootUuid.empty())
        return;

    // Find the current instance root in the scene graph.
    kObject *currentRoot = findInTree(targetScene->getRootNode(), rootUuid);
    if (!currentRoot)
        return;

    // Destroy the old subtree.
    kScene *savedScene = scene;
    scene = targetScene;

    currentRoot->detachFromParent();
    deleteObjectRecursive(currentRoot);

    // Rebuild from the JSON snapshot.
    kAssetManager *am = getAssetManager();
    kObject *newRoot = loadObjectFromJson(stateJson, targetScene, world,
                                           am, projectPath, editorCamera, nullptr);
    scene = savedScene;
    if (!newRoot)
        return;

    // Re-apply per-instance properties.
    newRoot->setPrefabRef(prefabUuid);
    if (!name.empty())
        newRoot->setName(name);
    newRoot->setActive(active);
    // Use force-setters so the transform is always restored, even when
    // the object is marked as static.
    newRoot->setPositionForced(pos);
    newRoot->setRotationForced(rot);
    newRoot->setScaleForced(scl);

    // Restore parent + sibling placement.
    kObject *sceneRoot = targetScene->getRootNode();
    if (parent && parent != sceneRoot)
        insertBefore(parent, newRoot, nextSibling);
    else if (nextSibling)
        insertBefore(sceneRoot, newRoot, nextSibling);

    // Restore selection.
    if (restoreSelection)
        selectedObject = newRoot;
    else if (!selectedDescendantUuid.empty())
    {
        std::function<kObject *(kObject *)> findUuid = [&](kObject *n) -> kObject *
        {
            if (!n) return nullptr;
            if (n->getUuid() == selectedDescendantUuid) return n;
            for (kObject *c : n->getChildren())
                if (kObject *f = findUuid(c)) return f;
            return nullptr;
        };
        if (kObject *found = findUuid(newRoot))
            selectedObject = found;
    }
    if (restoreInList && std::find(selectedObjects.begin(), selectedObjects.end(),
                                    rootUuid) == selectedObjects.end())
        selectedObjects.push_back(rootUuid);

    if (panelHierarchy)
        panelHierarchy->refreshList();
}

void Manager::clearPrefabTemplateCache()
{
    prefabTemplateCache.clear();
    // Foliage spawns cache the parsed template per file; drop it together with
    // the dirty-check cache so an edited prefab is re-read on the next spawn.
    foliagePrefabCache.clear();
}

kTexture3D *Manager::getProjectVolume(const kString &volumeUuid, const kString &uniformName)
{
    if (volumeUuid.empty())
        return nullptr;
    auto cit = volumeCache.find(volumeUuid);
    if (cit != volumeCache.end())
        return cit->second;
    kAssetManager *am = getAssetManager();
    if (!am)
        return nullptr;
    auto fit = fileMap.find(volumeUuid);
    if (fit == fileMap.end() || fit->second.type != "volume")
        return nullptr;
    const fs::path filePath = projectPath / "Assets" / fit->second.path;
    kTexture3D *tex = am->loadTexture3D(filePath.string(), uniformName);
    if (tex)
        volumeCache[volumeUuid] = tex;
    return tex;
}

kTexture2D *Manager::getProjectTexture(const kString &textureUuid, const kString &uniformName)
{
    if (textureUuid.empty())
        return nullptr;

    // A texture used as a normal map must be sampled in linear space, no matter
    // its own color-space setting — sampling normal vectors through sRGB decode
    // tilts them and wrecks the lighting. The packed Metal/Rough/AO map is
    // likewise data (R = AO, G = roughness, B = metallic) and must never be
    // sRGB-decoded. Cache that variant under a distinct key so the same image
    // used as albedo (sRGB) and as data (linear) coexist.
    const bool forceLinear = (uniformName == "normalMap" ||
                              uniformName == "metalRoughAOMap");
    kString cacheKey = forceLinear ? (textureUuid + "#linear") : textureUuid;

    auto cit = textureCache.find(cacheKey);
    if (cit != textureCache.end())
        return cit->second;

    kAssetManager *am = getAssetManager();
    if (!am)
        return nullptr;

    kTexture2D *tex = nullptr;
    auto fit = fileMap.find(textureUuid);
    if (fit != fileMap.end() && fit->second.type == "image")
    {
        // Per-texture import settings written by the Image Import Settings panel.
        bool sRGB = true;
        int wrapMode = 0;
        int filterMode = 1;
        fs::path metaPath = projectPath / "Library" / "Metadata" / (textureUuid + ".json");
        if (fs::exists(metaPath))
        {
            try
            {
                std::ifstream mf(metaPath);
                nlohmann::json mj;
                mf >> mj;
                // Channel: 0=sRGB, 1=Linear Color, 2=Linear Grayscale (migrate old bool).
                int channel = mj.value("channel", mj.value("sRGB", true) ? 0 : 1);
                sRGB = (channel == 0);
                wrapMode = mj.value("wrapMode", 0);
                filterMode = mj.value("filterMode", 1);
            }
            catch (...)
            {
            }
        }
        if (forceLinear)
            sRGB = false; // normal maps are always linear

        // Prefer the imported .dds in Library (resized/compressed per settings).
        // Fall back to the original image in Assets/ if it isn't imported yet
        // (loadTexture2D reads PNG/JPG via stb_image but not .dds).
        fs::path ddsPath = projectPath / "Library" / "ImportedAssets" / (textureUuid + ".dds");
        if (fs::exists(ddsPath))
            tex = am->loadTexture2DDDS(ddsPath.string(), uniformName, sRGB, wrapMode, filterMode);

        if (!tex)
        {
            fs::path imgPath = projectPath / "Assets" / fit->second.path;
            if (fs::exists(imgPath))
                tex = am->loadTexture2D(imgPath.string(), uniformName,
                                        sRGB ? kTextureFormat::TEX_FORMAT_SRGBA
                                             : kTextureFormat::TEX_FORMAT_RGBA);
        }
    }
    textureCache[cacheKey] = tex; // cache even if null, to avoid re-probing
    return tex;
}

bool Manager::sampleMaterialTextureAverage(kTexture *texture, kVec3 &outAverage)
{
    if (texture == nullptr)
        return false;

    auto srgbToLinear = [](float c) -> float
    {
        c = std::clamp(c, 0.0f, 1.0f);
        return (c <= 0.04045f) ? (c / 12.92f)
                               : std::pow((c + 0.055f) / 1.055f, 2.4f);
    };

    kTexture2D *tex2d = dynamic_cast<kTexture2D *>(texture);
    unsigned char *pixels = tex2d ? tex2d->getData() : nullptr;
    int width = tex2d ? tex2d->getWidth() : 0;
    int height = tex2d ? tex2d->getHeight() : 0;
    int channels = tex2d ? tex2d->getChannels() : 0;
    unsigned char *ownedPixels = nullptr;

    if (pixels == nullptr && tex2d != nullptr)
    {
        // Textures are uploaded with keepData=false, so walk back from the
        // cached GPU texture to the project image and decode it for the bake.
        kString uuid;
        for (const auto &cached : textureCache)
        {
            if (cached.second != tex2d)
                continue;
            uuid = cached.first;
            const size_t hashPos = uuid.find('#');
            if (hashPos != kString::npos)
                uuid = uuid.substr(0, hashPos);
            break;
        }
        if (!uuid.empty())
        {
            auto fileIt = fileMap.find(uuid);
            if (fileIt != fileMap.end() && fileIt->second.type == "image")
            {
                const fs::path imagePath = projectPath / "Assets" / fileIt->second.path;
                int w = 0, h = 0, comp = 0;
                pixels = stbi_load(imagePath.string().c_str(), &w, &h, &comp, 3);
                if (pixels)
                {
                    ownedPixels = pixels;
                    width = w;
                    height = h;
                    channels = 3;
                }
            }
        }
    }

    bool hasAverage = false;
    if (pixels != nullptr && width > 0 && height > 0 && channels > 0)
    {
        const int stepX = std::max(1, width / 64);
        const int stepY = std::max(1, height / 64);
        kVec3 sum(0.0f);
        int count = 0;
        for (int y = 0; y < height; y += stepY)
        {
            for (int x = 0; x < width; x += stepX)
            {
                const unsigned char *p = pixels +
                    ((size_t)y * (size_t)width + (size_t)x) * (size_t)channels;
                const float r = (float)p[0] / 255.0f;
                const float g = channels >= 3 ? (float)p[1] / 255.0f : r;
                const float b = channels >= 3 ? (float)p[2] / 255.0f : r;
                sum += kVec3(srgbToLinear(r), srgbToLinear(g), srgbToLinear(b));
                ++count;
            }
        }
        if (count > 0)
        {
            outAverage = sum / (float)count;
            hasAverage = true;
        }
    }

    if (ownedPixels)
        stbi_image_free(ownedPixels);
    return hasAverage;
}

kVec3 Manager::resolveMaterialAlbedo(kMaterial *material)
{
    if (material == nullptr)
        return kVec3(1.0f);

    // The renderer uploads `material.diffuse` from the dynamic parameter map
    // (PBR base colour / Phong diffuse are edited through it), so the parameter
    // is authoritative; kMaterial::getDiffuseColor() can still be its default.
    kVec3 baseColor = material->getDiffuseColor();
    {
        const auto &params = material->getParams();
        auto diffIt = params.find("material.diffuse");
        if (diffIt != params.end() && diffIt->second.type == kMaterialParamType::VEC3)
        {
            baseColor = kVec3(diffIt->second.value.x,
                              diffIt->second.value.y,
                              diffIt->second.value.z);
        }
    }

    // Locate the material's albedo/diffuse sampler (PBR uses albedoMap, Phong
    // uses diffuseMap, terrains use u_AlbedoMap[...]).
    kTexture *albedoTex = nullptr;
    for (const auto &entry : material->getParams())
    {
        if (entry.second.type != kMaterialParamType::SAMPLER2D || entry.second.texture == nullptr)
            continue;
        std::string name = entry.first;
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (name.find("albedo") != std::string::npos ||
            name.find("diffuse") != std::string::npos ||
            name.find("basecolor") != std::string::npos ||
            name.find("base_color") != std::string::npos)
        {
            albedoTex = entry.second.texture;
            break;
        }
    }
    kVec3 average(1.0f);
    if (albedoTex == nullptr || !sampleMaterialTextureAverage(albedoTex, average))
        return baseColor;
    return kVec3(baseColor.r * average.r, baseColor.g * average.g, baseColor.b * average.b);
}

kVec3 Manager::resolveMaterialEmissive(kMaterial *material)
{
    if (material == nullptr)
        return kVec3(0.0f);

    // Same rule as the renderer: `material.emissive` is the edited parameter;
    // emissiveMap adds its colour on top (shader: (emissiveTex + material.emissive) *
    // material.emissivePower). The power is the GI intensity control.
    kVec3 emissive = material->getEmissiveColor();
    float emissivePower = 1.0f;
    {
        const auto &params = material->getParams();
        auto emIt = params.find("material.emissive");
        if (emIt != params.end() && emIt->second.type == kMaterialParamType::VEC3)
        {
            emissive = kVec3(emIt->second.value.x,
                             emIt->second.value.y,
                             emIt->second.value.z);
        }
        auto pwIt = params.find("material.emissivePower");
        if (pwIt != params.end() &&
            (pwIt->second.type == kMaterialParamType::FLOAT ||
             pwIt->second.type == kMaterialParamType::INT))
        {
            emissivePower = std::max(0.0f, pwIt->second.value.x);
        }
    }

    kTexture *emissiveTex = nullptr;
    for (const auto &entry : material->getParams())
    {
        if (entry.second.type != kMaterialParamType::SAMPLER2D || entry.second.texture == nullptr)
            continue;
        std::string name = entry.first;
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (name.find("emissive") != std::string::npos)
        {
            emissiveTex = entry.second.texture;
            break;
        }
    }
    kVec3 mapAverage(0.0f);
    if (emissiveTex != nullptr && sampleMaterialTextureAverage(emissiveTex, mapAverage))
        emissive += mapAverage;
    return emissive * emissivePower;
}

/**
 * @brief Build image import options from a texture's Library metadata.
 *
 * Shared by the batch import and reimportTexture so a re-import always honours
 * the settings chosen in the Image Import Settings panel instead of silently
 * reverting to defaults. Keys absent from the metadata fall back to @p base
 * (notably alphaSource = Input Alpha, so an image that was never configured is
 * never forced opaque).
 *
 * sRGB, wrap and filter are load-time only, so they are not part of the
 * returned options — getProjectTexture reads those straight from the .meta.
 *
 * @param metaPath Path to `Library/Metadata/<uuid>.json` (may not exist).
 * @param base     Defaults used for any key missing from the metadata.
 */
static ImageImportOptions imageImportOptionsFromJson(const nlohmann::json &mj,
                                                     const ImageImportOptions &base)
{
    ImageImportOptions opt = base;
    if (!mj.is_object() || mj.empty())
        return opt;

    try
    {
        static const int kMaxSizes[] = {32, 64, 128, 256, 512, 1024, 2048, 4096};
        int sizeIdx = mj.value("maxSizeIndex", 7);
        sizeIdx = std::max(0, std::min(7, sizeIdx));
        opt.maxSize = kMaxSizes[sizeIdx];
        opt.compression = mj.value("compression", opt.compression);
        opt.alphaSource = mj.value("alphaSource", opt.alphaSource);
        // Channel: 0=sRGB, 1=Linear Color, 2=Linear Grayscale (migrate old bool).
        int channel = mj.value("channel", mj.value("sRGB", true) ? 0 : 1);
        opt.sRGB = (channel == 0);
        opt.grayscale = (channel == 2);
        opt.generateMipmap = mj.value("generateMipmap", opt.generateMipmap);
        opt.flipVertical = mj.value("flipVertical", opt.flipVertical);

        // Normal map (imageType 3): linear data, with its own options.
        opt.isNormalMap = (mj.value("imageType", 0) == 3);
        opt.flipGreen = mj.value("flipGreen", opt.flipGreen);
        opt.fromGrayscale = mj.value("fromGrayscale", opt.fromGrayscale);
        opt.bumpiness = mj.value("bumpiness", opt.bumpiness);
        opt.normalFilter = mj.value("normalFilter", opt.normalFilter);
    }
    catch (...)
    {
    }
    return opt;
}

static ImageImportOptions imageImportOptionsFromMeta(const fs::path &metaPath,
                                                     const ImageImportOptions &base)
{
    return imageImportOptionsFromJson(readJsonObjectFile(metaPath), base);
}

bool Manager::reimportTexture(const kString &textureUuid)
{
    auto fit = fileMap.find(textureUuid);
    if (fit == fileMap.end() || fit->second.type != "image")
        return false;

    fs::path srcPath = projectPath / "Assets" / fit->second.path;
    if (!fs::exists(srcPath))
        return false;

    // A manual re-import always retries, even after a failed attempt.
    failedImports.erase(textureUuid);

    fs::path ddsPath = projectPath / "Library" / "ImportedAssets" / (textureUuid + ".dds");

    // Map the inspector's import settings to converter options. The settings are
    // read from the Library metadata, backed by the git-tracked store, so a
    // re-import after a project move cannot silently revert to the defaults.
    ImageImportOptions opt = imageImportOptionsFromJson(assetSettingsFor(textureUuid, srcPath),
                                                        ImageImportOptions{});

    std::error_code ec;
    fs::create_directories(ddsPath.parent_path(), ec);
    if (!convertImageToDDS(srcPath, ddsPath, opt))
    {
        if (panelConsole)
            panelConsole->addLog(LogLevel::Error, "[Import] Failed to reimport texture '%s'",
                                 srcPath.generic_string().c_str());
        return false;
    }

    // Drop the cached GPU texture(s) so the next material build reloads the new
    // .dds, then rebuild every object's material so the change shows live.
    // Both the default (sRGB) and the normal-map (linear) variants are evicted.
    textureCache.erase(textureUuid);
    textureCache.erase(textureUuid + "#linear");
    ++textureReloadGeneration;
    reapplyStoredMaterials();
    return true;
}

bool Manager::reimportMesh(const kString &meshUuid)
{
    auto fit = fileMap.find(meshUuid);
    if (fit == fileMap.end() || fit->second.type != "mesh")
        return false;

    fs::path srcPath = projectPath / "Assets" / fit->second.path;
    if (!fs::exists(srcPath))
        return false;

    // A manual re-import always retries, even after a failed attempt.
    failedImports.erase(meshUuid);

    fs::path glbPath = projectPath / "Library" / "ImportedAssets" / (meshUuid + ".glb");
    fs::path thumbPath = projectPath / "Library" / "Thumbnails" / (meshUuid + ".png");

    // Settings come from the Library metadata, with the git-tracked store filling
    // any gap, so a re-import after a project move keeps the user's scale and
    // tangents instead of reverting to the importer's defaults.
    json settings = assetSettingsFor(meshUuid, srcPath);
    MeshImportOptions opt;
    opt.scaleFactor = settings.value("scaleFactor", 1.0f);
    opt.tangents = settings.value("tangents", 0);
    opt.importAnimation = settings.value("importAnimation", true);
    opt.generateLightmapUV = settings.value("generateLightmapUV", false);

    std::error_code ec;
    fs::create_directories(glbPath.parent_path(), ec);
    std::string err;
    std::vector<std::string> warns;
    bool ok = convertMeshToGlbEx(srcPath, glbPath, opt, &err, &warns);
    if (panelConsole)
        for (const std::string &w : warns)
            panelConsole->addLog(LogLevel::Warning, "[Import] %s: %s",
                                 srcPath.generic_string().c_str(), w.c_str());
    if (!ok)
    {
        std::cerr << "reimportMesh failed for " << srcPath << ": " << err << "\n";
        if (panelConsole)
            panelConsole->addLog(LogLevel::Error, "[Import] Failed to reimport mesh '%s': %s",
                                 srcPath.generic_string().c_str(),
                                 err.empty() ? "unknown error" : err.c_str());
        return false;
    }

    // Regenerate the thumbnail from the new .glb (deleted so it isn't skipped).
    if (fs::exists(thumbPath))
        fs::remove(thumbPath, ec);
    thumbnailQueue.push_back({meshUuid, glbPath, thumbPath, "mesh"});

    // Queue a deferred reload so scene instances pick up the new geometry. Done
    // next frame (not here) to avoid tearing down objects mid panel-draw.
    if (std::find(pendingMeshReloads.begin(), pendingMeshReloads.end(), meshUuid) == pendingMeshReloads.end())
        pendingMeshReloads.push_back(meshUuid);

    // Keep the model selected through the refresh so the inspector doesn't blank out.
    if (panelProject)
    {
        panelProject->pendingSelectUuid = meshUuid;
        panelProject->triggerRefresh();
    }
    return true;
}

bool Manager::reimportAudio(const kString &audioUuid)
{
    auto fit = fileMap.find(audioUuid);
    if (fit == fileMap.end() || fit->second.type != "audio")
        return false;

    fs::path srcPath = projectPath / "Assets" / fit->second.path;
    if (!fs::exists(srcPath))
        return false;

    // A manual re-import always retries, even after a failed attempt.
    failedImports.erase(audioUuid);

    fs::path wavPath = projectPath / "Library" / "ImportedAssets" / (audioUuid + ".wav");
    fs::path thumbPath = projectPath / "Library" / "Thumbnails" / (audioUuid + ".png");

    // Settings come from the Library metadata, with the git-tracked store filling
    // any gap, so a re-import after a project move keeps the user's crop/gain/
    // pitch instead of reverting to the importer's defaults.
    AudioImportOptions opt = audioImportOptionsFromJson(assetSettingsFor(audioUuid, srcPath));

    std::error_code ec;
    fs::create_directories(wavPath.parent_path(), ec);
    if (!convertAudioToWav(srcPath, wavPath, opt))
    {
        std::cerr << "reimportAudio failed for " << srcPath << "\n";
        if (panelConsole)
            panelConsole->addLog(LogLevel::Error, "[Import] Failed to reimport audio '%s'",
                                 srcPath.generic_string().c_str());
        return false;
    }

    // Stop a running preview of the old clip so the next Play loads the new WAV.
    if (audioPreviewClip && audioPreviewAssetUuid == audioUuid)
        stopAudioPreview();

    // Drop the cached 2D UI-sound clip so the next play reloads the edited WAV.
    auto uiIt = uiSoundClips.find(audioUuid);
    if (uiIt != uiSoundClips.end())
    {
        if (uiSoundManager && uiIt->second)
        {
            uiIt->second->stop();
            uiSoundManager->unloadAudio(uiIt->second);
        }
        uiSoundClips.erase(uiIt);
    }

    // Regenerate the waveform thumbnail from the converted (cropped) WAV.
    if (fs::exists(thumbPath))
        fs::remove(thumbPath, ec);
    thumbnailQueue.push_back({audioUuid, wavPath, thumbPath, "audio"});

    // Keep the asset selected through the refresh so the inspector doesn't blank out.
    if (panelProject)
    {
        panelProject->pendingSelectUuid = audioUuid;
        panelProject->triggerRefresh();
    }
    return true;
}

// Recursively walk a node subtree and collect kMesh objects whose refName
// matches a pending reload UUID. Returns {mesh, parent} pairs.
static void collectMeshMatches(kObject *node, const std::vector<kString> &pending,
                               std::vector<std::pair<kObject *, kObject *>> &out)
{
    kMesh *m = dynamic_cast<kMesh *>(node);
    if (m && !m->getRefName().empty() &&
        std::find(pending.begin(), pending.end(), m->getRefName()) != pending.end())
    {
        out.push_back({node, node->getParent()});
    }
    for (kObject *child : node->getChildren())
        collectMeshMatches(child, pending, out);
}

void Manager::processPendingMeshReloads()
{
    if (pendingMeshReloads.empty())
        return;

    // Process one world's scenes: find matching meshes, detach/delete/reload.
    auto processScenes = [&](kWorld *w, kAssetManager *am) -> bool {
        if (!w) return false;
        bool any = false;
        auto scenes = w->getScenes();
        // Skip index 0 for the main world (editor gizmo scene); the prefab
        // world has no editor scene so process all of its scenes.
        size_t start = (w == world) ? 1 : 0;
        for (size_t si = start; si < scenes.size(); ++si)
        {
            kScene *s = scenes[si];
            if (!s || !s->getRootNode()) continue;

            // Recursively collect all meshes in this scene whose asset UUID
            // is queued for reload (handles nested / prefab-instance meshes).
            std::vector<std::pair<kObject *, kObject *>> matches; // {mesh, parent}
            for (kObject *child : s->getRootNode()->getChildren())
                collectMeshMatches(child, pendingMeshReloads, matches);

            std::vector<nlohmann::json> snapshots;
            snapshots.reserve(matches.size());
            for (auto &pair : matches)
                snapshots.push_back(pair.first->serialize());

            for (size_t i = 0; i < matches.size(); ++i)
            {
                kObject *obj    = matches[i].first;
                kObject *parent = matches[i].second;

                // Drop selection if it points into the subtree being freed.
                if (selectedObject == obj)
                    selectedObject = nullptr;
                selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(),
                                                  obj->getUuid()),
                                      selectedObjects.end());

                // Detach from parent (scene root or another object), then delete.
                obj->detachFromParent();
                deleteObjectRecursive(obj);

                // Reload. Top-level objects (parent is scene root) pass nullptr
                // so loadObjectFromJson calls scene->addMesh. Nested objects
                // pass the original parent so the new mesh is re-parented.
                bool isTopLevel = (parent == s->getRootNode() || parent == nullptr);
                loadObjectFromJson(snapshots[i], s, w, am, projectPath,
                                   editorCamera, isTopLevel ? nullptr : parent);
                any = true;
            }
        }
        return any;
    };

    kAssetManager *am = getAssetManager();
    bool any = processScenes(world, am);

    // Also process the prefab world when prefab editing is active.
    if (prefabEditing && prefabWorld)
    {
        kDriver *savedDriver = kDriver::getCurrent();
        if (prefabRenderer && prefabRenderer->getDriver())
        {
            prefabRenderer->getDriver()->makeCurrent(window);
            kDriver::setCurrent(prefabRenderer->getDriver());
        }
        any |= processScenes(prefabWorld, prefabAssetManager ? prefabAssetManager : am);
        if (savedDriver)
        {
            savedDriver->makeCurrent(window);
            kDriver::setCurrent(savedDriver);
        }
    }

    pendingMeshReloads.clear();

    if (any)
    {
        reapplyStoredMaterials();
        if (panelHierarchy)
            panelHierarchy->refreshList();
    }
}

void Manager::applyAssetReload(const kString &uuid)
{
    if (uuid.empty())
        return;

    auto fit = fileMap.find(uuid);
    if (fit == fileMap.end())
        return;

    const kString &type = fit->second.type;

    if (type == "mesh")
    {
        // Rebuild every scene instance that references this mesh. Deferred (like
        // reimportMesh) so the old objects are never torn down mid panel-draw;
        // processPendingMeshReloads picks this up on the next frame.
        if (std::find(pendingMeshReloads.begin(), pendingMeshReloads.end(), uuid) ==
            pendingMeshReloads.end())
            pendingMeshReloads.push_back(uuid);
    }
    else if (type == "image")
    {
        // Drop the cached GPU texture(s) so the next material build reloads the new
        // .dds, then rebuild materials on every scene object so the change shows.
        // Both the default (sRGB) and the normal-map (linear) variants are evicted.
        textureCache.erase(uuid);
        textureCache.erase(uuid + "#linear");
        ++textureReloadGeneration;
        reapplyStoredMaterials();
    }
    else if (type == "material" || type == "shader")
    {
        // The source is read directly (no Library/ImportedAssets conversion), so
        // rebuilding the stored materials is all that is needed to pick up the
        // edit — for a shader this also drops the stale kShader* held by materials,
        // since checkAssetChange() already cleared shaderCache.
        reapplyStoredMaterials();
    }
    else if (type == "prefab")
    {
        // Re-expand every instance so the prefab the world references reflects
        // the refreshed source.
        refreshAllPrefabInstances(uuid);
    }
}

bool Manager::isAssetReferencedByOpenScene(const kString &uuid)
{
    if (uuid.empty())
        return false;

    // Distinct material UUIDs found while walking the scene graph. Image and
    // shader references are not stored on the object directly — they live in
    // the .mat files the objects point at — so they are resolved afterwards.
    std::set<kString> materialUuids;

    std::function<bool(kObject *)> walk = [&](kObject *node) -> bool
    {
        if (!node)
            return false;

        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            if (mesh->getRefName() == uuid)
                return true;
        }
        if (node->getMaterialUuid() == uuid)
            return true;
        if (node->getPrefabRef() == uuid)
            return true;
        if (node->getTemplateUuid() == uuid)
            return true;
        if (node->getAnimatorRef() == uuid)
            return true;
        if (kLight *light = dynamic_cast<kLight *>(node))
        {
            if (light->getLightTextureUuid() == uuid)
                return true;
        }

        if (!node->getMaterialUuid().empty())
            materialUuids.insert(node->getMaterialUuid());

        for (kObject *child : node->getChildren())
            if (walk(child))
                return true;
        return false;
    };

    auto scanWorld = [&](kWorld *w) -> bool
    {
        if (!w)
            return false;
        for (kScene *s : w->getScenes())
        {
            if (!s || !s->getRootNode())
                continue;
            for (kObject *child : s->getRootNode()->getChildren())
                if (walk(child))
                    return true;
        }
        return false;
    };

    if (scanWorld(world))
        return true;
    // The prefab world is only live while the prefab editor is active.
    if (prefabEditing && scanWorld(prefabWorld))
        return true;

    // Only images and shaders are referenced indirectly (through a material's
    // .mat file); for every other type the scene-graph walk above is decisive,
    // so skip the file reads.
    auto assetIt = fileMap.find(uuid);
    if (assetIt == fileMap.end())
        return false;
    const kString &assetType = assetIt->second.type;
    if (assetType != "image" && assetType != "shader")
        return false;

    // Resolve each material the scene references and look for the asset UUID in
    // its shader link, its dynamic sampler parameters or its legacy texture keys.
    for (const kString &matUuid : materialUuids)
    {
        auto fit = fileMap.find(matUuid);
        if (fit == fileMap.end() || fit->second.type != "material")
            continue;

        json matJson;
        try
        {
            std::ifstream f(projectPath / "Assets" / fit->second.path);
            if (!f)
                continue;
            matJson = json::parse(f);
        }
        catch (...)
        {
            continue;
        }

        if (matJson.value("shader_uuid", kString("")) == uuid)
            return true;

        if (matJson.contains("params") && matJson["params"].is_object())
        {
            for (const auto &param : matJson["params"].items())
                if (param.value().is_string() && param.value().get<kString>() == uuid)
                    return true;
        }

        for (const char *key : {"texture_albedo", "texture_normal", "texture_specular",
                                "texture_glossiness", "texture_metallic_roughness",
                                "texture_ao", "texture_emissive"})
        {
            if (matJson.value(key, kString("")) == uuid)
                return true;
        }
    }

    return false;
}

kShader *Manager::getRawShader(const kString &shaderUuid)
{
    if (shaderUuid.empty())
        return nullptr;
    auto cit = shaderCache.find(shaderUuid);
    if (cit != shaderCache.end())
        return cit->second;

    kShader *shader = nullptr;
    auto fit = fileMap.find(shaderUuid);
    if (fit != fileMap.end() && fit->second.type == "shader")
    {
        fs::path path = projectPath / "Assets" / fit->second.path;

        // Shader source is never translated by the engine: each backend loads its
        // own variant.  On DirectX 11 the .hlsl sibling of the raw shader asset is
        // used when it exists; otherwise the GLSL file is loaded and the D3D11
        // driver reports that it cannot compile GLSL.
        kDriver *activeDriver = kDriver::getCurrent();
        const bool backendIsD3D11 =
            (activeDriver != nullptr &&
             activeDriver->getRendererType() == kRendererType::RENDERER_D3D11);

        if (backendIsD3D11)
        {
            fs::path hlslPath = path;
            hlslPath.replace_extension(".hlsl");
            if (fs::exists(hlslPath))
                path = hlslPath;
        }

        std::ifstream f(path);
        if (f)
        {
            std::stringstream ss;
            ss << f.rdbuf();
            shader = new kShader();
            if (backendIsD3D11)
                shader->loadHlslCodeDX11(ss.str());
            else
                shader->loadGlslCode(ss.str());
            if (shader->getShaderProgram() == 0)
            {
                delete shader;
                shader = nullptr;
            }
        }
    }
    shaderCache[shaderUuid] = shader; // cache misses too, to avoid re-probing
    return shader;
}

kString Manager::getMaterialShaderSource(const nlohmann::json &matJson)
{
    kString shaderUuid = matJson.value("shader_uuid", std::string(""));
    if (!shaderUuid.empty())
    {
        auto fit = fileMap.find(shaderUuid);
        if (fit != fileMap.end() && fit->second.type == "shader")
        {
            std::ifstream f(projectPath / "Assets" / fit->second.path);
            if (f)
            {
                std::stringstream ss;
                ss << f.rdbuf();
                return ss.str();
            }
        }
        return "";
    }
    kString resName = builtinShaderResource(matJson.value("shader", std::string("Phong")));
    return resName.empty() ? kString("") : getEmbeddedResourceText(resName);
}

kMaterial *Manager::buildMaterialFromJson(const nlohmann::json &matJson)
{
    kAssetManager *am = getAssetManager();
    if (!am)
        return nullptr;

    // Resolve the shader: a referenced raw shader asset, else a built-in.
    kString shaderUuid = matJson.value("shader_uuid", std::string(""));
    kShader *shader = nullptr;
    if (!shaderUuid.empty())
    {
        shader = getRawShader(shaderUuid);
    }
    else
    {
        kString resName = builtinShaderResource(matJson.value("shader", std::string("Phong")));
        if (resName.empty())
            resName = "SHADER_MESH_PHONG";
        shader = am->loadGlslFromResource(resName.c_str());
    }
    if (!shader || shader->getShaderProgram() == 0)
        return nullptr;

    kString source = getMaterialShaderSource(matJson);

    // The material itself is caller-owned (the preview deletes it each rebuild;
    // object assignment keeps it). Its shader and textures stay asset-manager-
    // owned, so deleting a material never frees those shared GPU resources.
    kMaterial *mat = new kMaterial();
    mat->setShader(shader);

    const nlohmann::json *params =
        (matJson.contains("params") && matJson["params"].is_object()) ? &matJson["params"] : nullptr;

    // Legacy top-level .mat key for a built-in @var name, so materials saved
    // before the @var system keep their look until re-saved.
    auto legacyKey = [](const kString &name) -> kString
    {
        if (name == "material.diffuse")
            return "diffuse";
        if (name == "material.ambient")
            return "ambient";
        if (name == "material.specular")
            return "specular";
        if (name == "material.emissive")
            return "emissive";
        if (name == "material.emissivePower")
            return "emissive_power";
        if (name == "material.shininess")
            return "shininess";
        if (name == "material.metallic")
            return "metallic";
        if (name == "material.roughness")
            return "roughness";
        if (name == "material.glossiness")
            return "glossiness";
        if (name == "material.tiling")
            return "uv_tiling";
        if (name == "albedoMap")
            return "texture_albedo";
        if (name == "normalMap")
            return "texture_normal";
        if (name == "metalRoughAOMap")
            return "texture_metallic_roughness";
        if (name == "specularMap")
            return "texture_specular";
        if (name == "glossinessMap")
            return "texture_glossiness";
        if (name == "emissiveMap")
            return "texture_emissive";
        return "";
    };
    auto valueFor = [&](const ShaderVar &v) -> const nlohmann::json *
    {
        if (params && params->contains(v.name))
            return &params->at(v.name);
        // The packed Metal/Rough/AO slot replaced the old separate
        // metallicRoughnessMap + aoMap pair. The glTF-style metallic/roughness
        // map already stores roughness in G and metallic in B, so reuse it
        // when the new key is missing (its R channel is either neutral 1.0 or
        // already occlusion). Keeps existing materials textured after upgrade.
        if (v.name == "metalRoughAOMap" && params &&
            params->contains("metallicRoughnessMap"))
        {
            const nlohmann::json &legacy = params->at("metallicRoughnessMap");
            if (legacy.is_string() && !legacy.get<std::string>().empty())
                return &legacy;
        }
        kString lk = legacyKey(v.name);
        if (!lk.empty() && matJson.contains(lk))
            return &matJson.at(lk);
        return nullptr;
    };
    auto readVecN = [](const nlohmann::json *j, int n, kVec4 def) -> kVec4
    {
        if (j && j->is_array() && (int)j->size() >= n)
            for (int i = 0; i < n && i < 4; ++i)
                def[i] = (*j)[i].get<float>();
        return def;
    };

    for (const ShaderVar &v : parseShaderVars(source))
    {
        const nlohmann::json *j = valueFor(v);
        if (v.type == "float")
        {
            float def = (v.name == "material.shininess")      ? 32.0f
                        : (v.name == "material.roughness")    ? 0.5f
                        : (v.name == "material.glossiness")   ? 1.0f
                        : (v.name == "material.emissivePower") ? 1.0f
                        : (v.name == "density")               ? 2.0f
                        : (v.name == "threshold")             ? 0.05f
                        : (v.name == "windowMax")             ? 1.0f
                        : (v.name == "brightness")            ? 1.0f
                                                              : 0.0f;
            const float fval = (j && j->is_number()) ? j->get<float>() : def;
            mat->setParamFloat(v.name, fval);
            // Keep the legacy kMaterial fields in sync so code paths that read
            // them directly (previews, thumbnails, default colour fallbacks)
            // see the authored values.
            if (v.name == "material.shininess")
                mat->setShininess(fval);
            else if (v.name == "material.metallic")
                mat->setMetallic(fval);
            else if (v.name == "material.roughness")
                mat->setRoughness(fval);
        }
        else if (v.type == "int")
            mat->setParamInt(v.name, (j && j->is_number()) ? j->get<int>()
                                       : (v.name == "steps" ? 128 : 0));
        else if (v.type == "bool")
            mat->setParamBool(v.name, (j && j->is_boolean()) ? j->get<bool>() : false);
        else if (v.type == "vec2")
        {
            kVec4 c = readVecN(j, 2, kVec4(1, 1, 0, 0));
            mat->setParamVec2(v.name, kVec2(c.x, c.y));
        }
        else if (v.type == "vec3")
        {
            // Emissive defaults to black (no emission); every other colour
            // parameter keeps the historical white default.
            const kVec4 def = (v.name == "material.emissive") ? kVec4(0, 0, 0, 0)
                                                              : kVec4(1, 1, 1, 0);
            kVec4 c = readVecN(j, 3, def);
            // Metallic/Roughness colours fall back to the authored scalar
            // factors so older materials keep their look when no explicit
            // colour is stored.
            if (!(j && j->is_array()) &&
                (v.name == "material.metallicColor" || v.name == "material.roughnessColor"))
            {
                float fallback = (v.name == "material.roughnessColor") ? 0.5f : 0.0f;
                const kString scalarName = (v.name == "material.metallicColor")
                                               ? "material.metallic"
                                               : "material.roughness";
                auto sit = mat->getParams().find(scalarName);
                if (sit != mat->getParams().end() &&
                    sit->second.type == kMaterialParamType::FLOAT)
                    fallback = sit->second.value.x;
                fallback = std::clamp(fallback, 0.0f, 1.0f);
                c = kVec4(fallback, fallback, fallback, 0.0f);
            }
            mat->setParamVec3(v.name, kVec3(c.x, c.y, c.z));
            if (v.name == "material.emissive")
                mat->setEmissiveColor(kVec3(c.x, c.y, c.z));
            else if (v.name == "material.diffuse")
                mat->setDiffuseColor(kVec3(c.x, c.y, c.z));
            else if (v.name == "material.ambient")
                mat->setAmbientColor(kVec3(c.x, c.y, c.z));
            else if (v.name == "material.specular")
                mat->setSpecularColor(kVec3(c.x, c.y, c.z));
        }
        else if (v.type == "vec4")
            mat->setParamVec4(v.name, readVecN(j, 4, kVec4(1, 1, 1, 1)));
        else if (v.type == "sampler2D" || v.type == "samplerCube" || v.type == "sampler3D")
        {
            kString uuid = (j && j->is_string()) ? j->get<std::string>() : kString("");
            if (v.type == "sampler3D")
            {
                kTexture3D *vol = getProjectVolume(uuid, v.name);
                if (vol)
                    mat->setParamSampler3D(v.name, vol);
            }
            else
            {
                kTexture2D *tex = getProjectTexture(uuid, v.name);
                if (tex)
                {
                    if (v.type == "sampler2D")
                        mat->setParamSampler2D(v.name, tex);
                    else
                        mat->setParamSamplerCube(v.name, tex);
                }
            }
        }
    }

    // Layered materials store their UV transform in the `layers` array. Push
    // those values into the per-layer uniform arrays so the renderer uploads
    // layer-owned tiling/offset/rotation instead of a material-wide transform.
    if (matJson.contains("layers") && matJson["layers"].is_array())
    {
        bool  globalRotate = false;
        float globalAngle = 0.0f;
        if (params)
        {
            if (params->contains("u_RotateUV") && (*params)["u_RotateUV"].is_number())
                globalRotate = (*params)["u_RotateUV"].get<float>() > 0.5f;
            if (params->contains("u_UVRotation") && (*params)["u_UVRotation"].is_number())
                globalAngle = (*params)["u_UVRotation"].get<float>();
        }

        int layerIndex = 0;
        for (const auto &layer : matJson["layers"])
        {
            if (!layer.is_object() || layerIndex >= kTerrain::kMaxTerrainLayers)
            {
                ++layerIndex;
                continue;
            }
            const kString idx = std::to_string(layerIndex);

            float tiling = layer.value("tiling", 16.0f);
            if (!layer.contains("tiling") && params)
            {
                const std::string tkey = "u_Tiling[" + idx + "]";
                if (params->contains(tkey) && (*params)[tkey].is_number())
                    tiling = (*params)[tkey].get<float>();
            }
            float ox = 0.0f, oy = 0.0f;
            if (layer.contains("uvOffset") && layer["uvOffset"].is_object())
            {
                ox = layer["uvOffset"].value("x", 0.0f);
                oy = layer["uvOffset"].value("y", 0.0f);
            }
            const bool rotate = layer.value("rotateUV", globalRotate);
            const float angle = layer.value("uvRotation", globalAngle);

            mat->setParamFloat("u_Tiling[" + idx + "]", tiling);
            mat->setParamFloat("u_UVOffsetX[" + idx + "]", ox);
            mat->setParamFloat("u_UVOffsetY[" + idx + "]", oy);
            mat->setParamFloat("u_RotateUV[" + idx + "]", rotate ? 1.0f : 0.0f);
            mat->setParamFloat("u_UVRotation[" + idx + "]", angle);
            ++layerIndex;
        }
    }

    mat->setSingleSided(matJson.value("single_sided", true));
    mat->setTransparent(matJson.value("transparent", 0) == 1
                            ? kTransparentType::TRANSP_TYPE_BLEND
                            : kTransparentType::TRANSP_TYPE_NONE);

    return mat;
}

bool Manager::applyMaterialToObject(kObject *obj, const fs::path &materialPath,
                                    const kString &materialUuid)
{
    if (!obj)
        return false;

    // Terrain tiles own their material: it is created with the tile, persisted in
    // Library/Terrains and deleted with the tile. Only the Terrain panel may edit
    // its parameters, so a .mat assignment is refused here (the Inspector picker
    // and viewport drag-drop both route through this function).
    if (obj->getType() == kNodeType::NODE_TYPE_TERRAIN)
        return false;
    if (kMesh *meshObj = dynamic_cast<kMesh *>(obj))
        if (meshObj->getSerializeType() == "terrain")
            return false;

    kAssetManager *am = getAssetManager();
    if (!am)
        return false;

    // Read the .mat JSON and build a runtime kMaterial. Mirrors
    // PanelInspector::rebuildMatViewMaterial — kept duplicated here to avoid
    // pulling the inspector into Manager's dependency surface.
    json matJson;
    try
    {
        std::ifstream f(materialPath);
        if (!f.is_open())
            return false;
        matJson = json::parse(f);
    }
    catch (...)
    {
        return false;
    }

    kMaterial *mat = buildMaterialFromJson(matJson);
    if (!mat)
        return false;

    // Apply to THIS node only (not its children). Material assignment is now
    // per-sub-mesh: drag-drop targets the exact sub-mesh hit by Object ID, and
    // the inspector picker targets the selected mesh. The geometry-less parent
    // of an imported model is never the target.
    obj->setMaterial(mat, /*setChildren*/ false);
    // Record the source asset UUID on the root so the assignment is persisted
    // on save and can be re-applied (and re-propagated) on load.
    obj->setMaterialUuid(materialUuid);
    projectSaved = false;
    refreshWindowTitle();
    return true;
}

void Manager::applyDefaultMaterialToObject(kObject *obj)
{
    if (!obj)
        return;
    kAssetManager *am = getAssetManager();
    if (!am)
        return;

    // Mirrors the default material assigned to freshly-created meshes.
    kShader *shader = am->loadGlslFromResource("SHADER_MESH_PHONG");
    kMaterial *mat = am->createMaterial(shader);
    mat->setAmbientColor(kVec3(1.0f, 1.0f, 1.0f));
    mat->setDiffuseColor(kVec3(0.5f, 0.5f, 0.5f));
    obj->setMaterial(mat, /*setChildren*/ false);
    obj->setMaterialUuid("");
    projectSaved = false;
    refreshWindowTitle();
}

// Recursively re-apply the stored material UUID for a node and its descendants.
static void reapplyMaterialsRecursive(Manager *mgr, kObject *node,
                                      const fs::path &projectPath)
{
    if (!node)
        return;
    const kString mu = node->getMaterialUuid();
    if (!mu.empty())
    {
        auto it = mgr->fileMap.find(mu);
        if (it != mgr->fileMap.end() && it->second.type == "material")
            mgr->applyMaterialToObject(node, projectPath / "Assets" / it->second.path, mu);
        // else: asset missing — keep the UUID, leave the default material.
    }
    // Projected light texture (cookie/gobo). Resolve the stored asset UUID
    // every rebuild so a re-imported image refreshes on the light as well.
    if (kLight *light = dynamic_cast<kLight *>(node))
    {
        kTexture2D *tex = nullptr;
        const kString tu = light->getLightTextureUuid();
        if (!tu.empty())
        {
            auto it = mgr->fileMap.find(tu);
            if (it != mgr->fileMap.end() && it->second.type == "image")
                tex = mgr->getProjectTexture(tu, "lightCookieMap");
        }
        light->setLightTexture(tex);
    }
    for (kObject *child : node->getChildren())
        reapplyMaterialsRecursive(mgr, child, projectPath);
}

void Manager::reapplyStoredMaterials()
{
    reapplyStoredMaterialsInWorld(world);

    // The prefab editor renders its own isolated world. Rebuild that world's
    // materials too so a material edit shows in the prefab panel while it is
    // open. Its shaders/textures belong to the prefab driver's context, so make
    // that driver current for the rebuild (mirrors processPendingMeshReloads).
    if (prefabEditing && prefabWorld)
    {
        kDriver *savedDriver = kDriver::getCurrent();
        if (prefabRenderer && prefabRenderer->getDriver())
        {
            prefabRenderer->getDriver()->makeCurrent(window);
            kDriver::setCurrent(prefabRenderer->getDriver());
        }
        reapplyStoredMaterialsInWorld(prefabWorld);
        if (savedDriver)
        {
            savedDriver->makeCurrent(window);
            kDriver::setCurrent(savedDriver);
        }
    }
}

void Manager::reapplyStoredMaterialsInWorld(kWorld *w)
{
    if (!w)
        return;
    for (kScene *s : w->getScenes())
        if (s && s->getRootNode())
            for (kObject *child : s->getRootNode()->getChildren())
                reapplyMaterialsRecursive(this, child, projectPath);
}

static void captureMaterialSubtreeRec(kObject *node, std::vector<MaterialSnapshot> &out)
{
    if (!node)
        return;
    out.push_back({node->getUuid(), node->getMaterial(), node->getMaterialUuid()});
    for (kObject *c : node->getChildren())
        captureMaterialSubtreeRec(c, out);
}

std::vector<MaterialSnapshot> Manager::captureMaterialSubtree(kObject *root)
{
    std::vector<MaterialSnapshot> snap;
    captureMaterialSubtreeRec(root, snap);
    return snap;
}

void Manager::restoreMaterialSubtree(const std::vector<MaterialSnapshot> &snap)
{
    for (const MaterialSnapshot &s : snap)
    {
        kObject *obj = findObjectByUuid(s.uuid);
        if (!obj)
            continue;
        obj->setMaterial(s.material, /*setChildren*/ false);
        obj->setMaterialUuid(s.materialUuid);
    }
    projectSaved = false;
    refreshWindowTitle();
}

// Free helper so the static loadObjectFromJson (which has no Manager) can use it.
static void assignImportChildUuidsRec(kObject *root)
{
    if (!root)
        return;
    for (kObject *c : root->getChildren())
    {
        // UUID-less descendants are the importer's sub-meshes: give them a
        // stable id and flag them so they stay out of serialization but become
        // selectable/duplicable in the hierarchy.
        if (c->getUuid().empty())
        {
            c->setUuid(generateUuid());
            c->setImportChild(true);
        }
        assignImportChildUuidsRec(c);
    }
}

void Manager::assignImportChildUuids(kObject *root)
{
    assignImportChildUuidsRec(root);
}

void Manager::deleteAssets(const std::vector<fs::path> &paths)
{
    for (const auto &p : paths)
    {
        if (!fs::exists(p))
            continue;

        std::error_code ec;
        if (fs::is_directory(p))
            fs::remove_all(p, ec);
        else
            fs::remove(p, ec);

        if (ec)
            std::cerr << "Failed to delete " << p << ": " << ec.message() << "\n";
    }

    checkAssetChange();
}

void Manager::reimportAsset(const kString &uuid)
{
    if (uuid.empty() || projectPath.empty())
        return;

    // Reimport is the user's way of saying "try again": forget a prior failure so
    // the import is queued even if the content is unchanged.
    failedImports.erase(uuid);

    // Delete the converted file in Library/ImportedAssets and the cached thumbnail
    // so checkAssetChange will re-import from the source. The metadata is kept on
    // purpose: it holds the user's import settings, and re-importing must honour
    // them instead of reverting to the importer's defaults.
    fs::path libDir = projectPath / "Library" / "ImportedAssets";

    // Try common extensions for mesh/image/audio
    static const char* kExts[] = {".glb", ".dds", ".wav", ".ogg", ".mp3", ".flac"};
    for (const char* ext : kExts)
    {
        fs::path cand = libDir / (uuid + ext);
        if (fs::exists(cand))
        {
            std::error_code ec;
            fs::remove(cand, ec);
            break;
        }
    }

    // Remove the cached thumbnail to force regeneration (the metadata stays — see
    // the note at the top of this function).
    fs::path thumbPath = projectPath / "Library" / "Thumbnails" / (uuid + ".png");
    if (fs::exists(thumbPath))
    {
        std::error_code ec;
        fs::remove(thumbPath, ec);
    }

    // Trigger re-import
    checkAssetChange();

    // Refresh the live world/scene so any object referencing this asset reflects
    // the change. checkAssetChange() queues a conversion task for mesh/image/audio;
    // those run on the import worker thread, so the refresh can only happen once
    // the batch finishes — drawImportPopup() then calls applyAssetReload() for
    // every UUID parked here. Asset types with no Library conversion (material,
    // shader, prefab, ...) have nothing to wait for, so refresh right away.
    bool conversionQueued = false;
    for (const ImportTask &t : importTasks)
    {
        if (t.uuid == uuid)
        {
            conversionQueued = true;
            break;
        }
    }

    if (conversionQueued)
        reimportReloadPending.insert(uuid);
    else
        applyAssetReload(uuid);
}

// ===========================================================================
// Animator controller runtime
// ===========================================================================

static kMesh *findFirstMeshInSubtree(kObject *node)
{
    if (!node)
        return nullptr;
    if (node->getType() == NODE_TYPE_MESH)
        return static_cast<kMesh *>(node);
    for (kObject *child : node->getChildren())
    {
        kMesh *mesh = findFirstMeshInSubtree(child);
        if (mesh)
            return mesh;
    }
    return nullptr;
}

// Collect every mesh part under `mesh` (the model root and all of its
// sub-meshes), regardless of bone count. The runtime animator is attached to
// all of them so whichever part the renderer draws receives the skinned pose;
// restricting this to bone-bearing parts left the drawn mesh in bind pose.
static void collectBoneMeshes(kMesh *mesh, std::vector<kMesh *> &out)
{
    if (!mesh)
        return;
    out.push_back(mesh);
    for (kObject *child : mesh->getChildren())
        if (child && child->getType() == NODE_TYPE_MESH)
            collectBoneMeshes(static_cast<kMesh *>(child), out);
}

static void animatorDebugLog(const std::string &msg)
{
    std::cerr << msg << "\n";
    std::ofstream f("D:\\Projects\\Kemena3D\\animator_debug.log", std::ios::app);
    if (f.is_open())
        f << msg << std::endl;
}

static float readMeshScaleFactor(const fs::path &projectPath, const std::string &uuid)
{
    if (uuid.empty())
        return 1.0f;

    fs::path metaPath = projectPath / "Library" / "Metadata" / (uuid + ".json");
    if (!fs::exists(metaPath))
        return 1.0f;

    try
    {
        std::ifstream mf(metaPath);
        nlohmann::json mj;
        mf >> mj;
        return mj.value("scaleFactor", 1.0f);
    }
    catch (...)
    {
    }
    return 1.0f;
}

static AnimState *findDefaultAnimatorState(AnimatorGraph &graph)
{
    // A blend tree is a playable entry state too (kind == BlendTree), not just
    // a plain clip state — isState() only covers kind == State. Selecting the
    // default must therefore consider both, otherwise a Blend Tree marked as
    // default is silently skipped and the controller boots into some other
    // state (so its parameters, e.g. front/right, never drive anything).
    auto playable = [](const AnimState &s) { return s.isState() || s.isBlendTree(); };

    // Prefer a default blend tree over a default plain clip state. A
    // parameter-driven blend tree is the gameplay entry state; the editor used
    // to enforce the default flag only on plain states, so a controller whose
    // blend tree was marked default can also carry a stale plain "Default
    // State" still flagged. Returning the first match in that case would boot
    // into the idle clip and leave front/right driving nothing.
    for (auto &s : graph.states)
        if (s.isBlendTree() && s.isDefault)
            return &s;

    for (auto &s : graph.states)
        if (playable(s) && s.isDefault)
            return &s;
    // Prefer a concrete clip state as the fallback, then any playable node.
    for (auto &s : graph.states)
        if (s.isState())
            return &s;
    for (auto &s : graph.states)
        if (playable(s))
            return &s;
    return nullptr;
}

static AnimState *resolveAnimatorPassthrough(RuntimeAnimator &rt, AnimState *target)
{
    std::set<int> visited;
    while (target && target->isAnchor() && !visited.count(target->id))
    {
        visited.insert(target->id);
        AnimState *next = nullptr;
        for (auto &t : rt.graph->transitions)
        {
            if (t.fromStateId != target->id)
                continue;
            next = rt.graph->findState(t.toStateId);
            if (next)
                break;
        }
        target = next;
    }
    return target;
}

// ---------------------------------------------------------------------------
// Blend tree runtime resolution
//
// The editor stores a blend tree as a list of motions, each linked to an
// animation state plus a 1D threshold or a 2D position. resolveBlendTreeChild()
// still returns the single nearest motion (used when entering a blend tree or
// leaving it through a transition); the per-frame pose itself is produced by
// the weighted multi-clip pass in stepAnimators(), which blends every motion
// the current parameter actually surrounds.
// ---------------------------------------------------------------------------

// The 2D weighting itself lives in blend_weights.h so the editor's embedded
// blend-tree preview computes exactly the same weights as the runtime.

static const AnimBlendChild *resolveBlendTreeChild(RuntimeAnimator &rt,
                                                   const AnimState *state,
                                                   float *outSpeed)
{
    if (outSpeed) *outSpeed = 1.0f;
    if (!state || !state->isBlendTree() || state->blendChildren.empty())
        return nullptr;

    const auto &vars = rt.animator ? rt.animator->getVariables() : rt.variables;
    float px = 0.0f, py = 0.0f;
    auto xit = vars.find(state->blendParamX);
    if (xit != vars.end()) px = xit->second;
    auto yit = vars.find(state->blendParamY);
    if (yit != vars.end()) py = yit->second;

    const AnimBlendChild *best = nullptr;
    float bestDist = 1e30f;
    for (const auto &c : state->blendChildren)
    {
        float dx = 0.0f, dy = 0.0f;
        if (state->blendType == AnimBlendType::TwoD)
        {
            dx = px - c.posX;
            dy = py - c.posY;
        }
        else
        {
            dx = px - c.threshold;
        }
        float d = dx * dx + dy * dy;
        if (d < bestDist) { bestDist = d; best = &c; }
    }

    if (best && outSpeed)
        *outSpeed = best->speed;
    return best;
}

/**
 * @brief Resolve the clip UUID and effective speed for a playable node.
 *
 * Normal states use their own animationUuid. Blend trees resolve the nearest
 * child motion and use the animation of the state it links to.
 */
static std::string animatorStateClipUuid(RuntimeAnimator &rt, const AnimState *state,
                                         float *outSpeed)
{
    if (outSpeed) *outSpeed = 1.0f;
    if (!state)
        return std::string();

    if (state->isBlendTree())
    {
        float childSpeed = 1.0f;
        const AnimBlendChild *child = resolveBlendTreeChild(rt, state, &childSpeed);
        if (outSpeed) *outSpeed = childSpeed * state->speed;
        if (!child || !rt.graph)
            return std::string();
        return rt.graph->blendChildAnimationUuid(*child);
    }

    if (outSpeed) *outSpeed = state->speed;
    return state->animationUuid;
}

static void enterAnimatorState(RuntimeAnimator &rt, AnimState *state)
{
    if (!state)
        return;
    rt.currentStateId = state->id;
    rt.stateTimeSeconds = 0.0f;
    std::string clipUuid = animatorStateClipUuid(rt, state, nullptr);
    auto it = rt.clipForState.find(clipUuid);
    if (it != rt.clipForState.end() && rt.animator)
        rt.animator->playAnimation(it->second);
}

static AnimState *evaluateAnimatorTransitions(RuntimeAnimator &rt, AnimState *state, float animSeconds,
                                              AnimTransition **outFired)
{
    if (!state || !rt.graph)
        return nullptr;

    // Locate the Any State node (there is at most one).
    int anyStateId = -1;
    for (auto &s : rt.graph->states)
        if (s.isAnyState()) { anyStateId = s.id; break; }

    for (auto &t : rt.graph->transitions)
    {
        const bool fromCurrent = (t.fromStateId == state->id);
        const bool fromAny     = (anyStateId >= 0 && t.fromStateId == anyStateId);
        if (!fromCurrent && !fromAny)
            continue;

        // An Any State transition never re-enters the state already playing and
        // carries no exit-time gating (that belongs to a concrete source state).
        if (fromAny && t.toStateId == state->id)
            continue;
        if (fromCurrent && t.hasExitTime && animSeconds < t.exitTime)
            continue;

        // A blend tree can additionally gate every outgoing transition on its
        // own exit time (Blending / Timing section of the blend-tree inspector).
        if (fromCurrent && state->hasExitTime && animSeconds < state->exitTime)
            continue;

        bool conditionsMet = true;
        for (auto &c : t.conditions)
        {
            if (!c.evaluate(rt.animator ? rt.animator->getVariables() : rt.variables))
            {
                conditionsMet = false;
                break;
            }
        }
        if (!conditionsMet)
            continue;

        AnimState *target = rt.graph->findState(t.toStateId);
        target = resolveAnimatorPassthrough(rt, target);
        if (target && target->id != state->id && target->isPlayable() && !target->isAnyState())
        {
            // Never transition into a node with no playable clip. The graph
            // would get stuck there (stepAnimators skips states whose clip
            // failed to load, before transitions are re-evaluated) and the
            // object would freeze in place. Skip such edges so the current
            // state keeps playing instead.
            std::string targetClip = animatorStateClipUuid(rt, target, nullptr);
            if (rt.clipForState.count(targetClip) == 0)
                continue;
            if (outFired)
                *outFired = &t;
            return target;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Bone-mask group weighting.
//
// A state (or blend-tree motion) may declare, per named mask group, how
// strongly it drives the masked bones. The engine blends a pose from weighted
// kPoseSamples. Two modes are supported:
//
//   * Absolute weighting (single-clip states, regionParticipation == false):
//     a group weight of w means "w of this state's pose plus (1 - w) of the
//     rest pose", so we emit a clip sample of weight (base * w) and a rest-pose
//     sample of weight (base * (1 - w)) carrying the same mask.
//
//   * Region participation (blend trees, regionParticipation == true): the mask
//     weight says how strongly this motion takes part in the region. A weight
//     of 0 contributes NOTHING — no clip sample and, crucially, no rest sample —
//     so the region is driven by the other motions that give it a positive
//     weight (the blended-pose pass normalises across the contributing samples).
//     This stops a zero-weight motion from dragging its bones back to the bind
//     pose instead of blending with its neighbours in the same blend tree.
//
// Regions not covered by any group are always driven at full strength by a
// sample masked to the complement of every group.
// ---------------------------------------------------------------------------
static void appendMaskedSamples(const RuntimeAnimator &rt,
                                const std::vector<AnimMaskWeight> &maskWeights,
                                kSkeletalAnimation *clip, float time, float baseWeight,
                                std::vector<kPoseSample> &out,
                                bool regionParticipation = false,
                                float participationFloor = 0.0f)
{
    const bool useMasks = rt.hasMaskGroups && !maskWeights.empty();
    if (!useMasks)
    {
        kPoseSample s;
        s.animation = clip;
        s.time      = time;
        s.weight    = baseWeight;
        out.push_back(s);
        return;
    }

    // Region not covered by any group: always fully driven.
    if (rt.restOfBodyMask)
    {
        kPoseSample s;
        s.animation = clip;
        s.time      = time;
        s.weight    = baseWeight;
        s.mask      = rt.restOfBodyMask.get();
        out.push_back(s);
    }

    // One region per authored group.
    for (const auto &entry : rt.maskGroupIndex)
    {
        const std::string &name = entry.first;
        const size_t       idx  = entry.second;
        if (idx >= rt.maskGroups.size() || !rt.maskGroups[idx])
            continue;
        const kAnimationMask *mask = rt.maskGroups[idx].get();

        float gw = 1.0f;
        for (const auto &mw : maskWeights)
            if (mw.maskName == name) { gw = std::max(0.0f, std::min(1.0f, mw.weight)); break; }

        if (regionParticipation)
        {
            // A weight of 0 means this motion does not animate the region: skip
            // it entirely (no clip, no rest pose) so the region is driven by the
            // other motions. Positive weights contribute the clip plus a small
            // coverage floor: when every covering motion's weighted contribution
            // momentarily reaches ~0 the floor keeps the region driven and hands
            // ownership over smoothly instead of snapping to the bind pose.
            if (gw <= 1e-5f)
                continue;

            const float w = baseWeight * gw + participationFloor * gw;
            if (w <= 1e-5f)
                continue;

            kPoseSample s;
            s.animation = clip;
            s.time      = time;
            s.weight    = w;
            s.mask      = mask;
            out.push_back(s);
            continue;
        }

        if (baseWeight * gw > 1e-5f)
        {
            kPoseSample s;
            s.animation = clip;
            s.time      = time;
            s.weight    = baseWeight * gw;
            s.mask      = mask;
            out.push_back(s);
        }
        if (gw < 1.0f - 1e-5f && baseWeight * (1.0f - gw) > 1e-5f)
        {
            kPoseSample s;
            s.restPose  = true;
            s.time      = time;
            s.weight    = baseWeight * (1.0f - gw);
            s.mask      = mask;
            out.push_back(s);
        }
    }
}

static bool buildRuntimeAnimator(Manager *mgr, kObject *obj)
{
    kString ref = obj->getAnimatorRef();
    if (ref.empty())
        return false;

    fs::path animPath = mgr->findAssetPathByUuid(ref);
    if (animPath.empty() || !fs::exists(animPath))
    {
        animatorDebugLog("[Animator] build: animator path missing for ref=" + ref);
        return false;
    }
    animatorDebugLog("[Animator] build: obj=" + obj->getUuid() + " animPath=" + animPath.string());

    nlohmann::json j;
    try
    {
        std::ifstream f(animPath);
        if (!f.is_open())
            return false;
        f >> j;
    }
    catch (...)
    {
        return false;
    }

    RuntimeAnimator rt;
    rt.objectUuid = obj->getUuid();
    rt.graph = std::make_shared<AnimatorGraph>();
    rt.graph->fromJson(j);

    kMesh *rootMesh = findFirstMeshInSubtree(obj);
    if (!rootMesh)
        return false;

    kAssetManager *am = mgr->getAssetManager();
    if (!am)
        return false;

    for (auto &v : rt.graph->variables)
        rt.variables[v.name] = v.defaultValue;

    // Load the clip referenced by each state and each blend-tree motion. Clips
    // for one model resolve to the same imported GLB; one load per animation
    // UUID is sufficient. A blend-tree motion may reference a clip no state
    // plays, so those UUIDs are collected alongside the states' own clips.
    std::vector<std::string> animUuids;
    auto addAnimUuid = [&](const std::string &u)
    {
        if (!u.empty() && std::find(animUuids.begin(), animUuids.end(), u) == animUuids.end())
            animUuids.push_back(u);
    };
    for (auto &st : rt.graph->states)
    {
        addAnimUuid(st.animationUuid);
        if (st.isBlendTree())
            for (auto &c : st.blendChildren)
                addAnimUuid(rt.graph->blendChildAnimationUuid(c));
    }

    for (const std::string &animUuid : animUuids)
    {
        if (rt.clipForState.count(animUuid))
            continue;

        fs::path clipPath = mgr->findAssetPathByUuid(animUuid);
        if (clipPath.empty() || !fs::exists(clipPath))
            continue;

        nlohmann::json aj;
        try
        {
            std::ifstream af(clipPath);
            if (!af.is_open())
                continue;
            af >> aj;
        }
        catch (...)
        {
            continue;
        }

        std::string meshUuid = aj.value("meshUuid", std::string());
        if (meshUuid.empty())
            continue;

        float startFrame = aj.value("startFrame", 0.0f);
        float endFrame   = aj.value("endFrame", 30.0f);
        rt.clipFrames[animUuid] = { startFrame, endFrame };

        // Root-motion options from the .animation asset: which channels are
        // extracted for scripts and baked out of the pose (see kAnimator).
        bool rootMotionRotation = aj.value("rootMotionRotation", false);
        bool rootMotionPositionY = aj.value("rootMotionPositionY", false);
        bool rootMotionPositionXZ = aj.value("rootMotionPositionXZ", false);
        rt.clipRootMotion[animUuid] = { rootMotionRotation, rootMotionPositionY, rootMotionPositionXZ };

        fs::path glbPath = mgr->projectPath / "Library" / "ImportedAssets" / (meshUuid + ".glb");
        if (!fs::exists(glbPath))
            continue;

        try
        {
            kSkeletalAnimation *clip = am->loadAnimation(glbPath.string(), rootMesh);
            if (!clip)
                continue;
            // stepAnimators drives time manually; zero speed stops the main
            // kRenderer from advancing the same clip a second time each frame.
            clip->setSpeed(0.0f);

            // Apply the .animation asset's root-motion options so scripts can
            // read the extracted deltas and the pose is baked accordingly.
            auto rmIt = rt.clipRootMotion.find(animUuid);
            if (rmIt != rt.clipRootMotion.end())
            {
                clip->setRootMotionRotation(rmIt->second[0]);
                clip->setRootMotionPositionY(rmIt->second[1]);
                clip->setRootMotionPositionXZ(rmIt->second[2]);
            }
            animatorDebugLog("[Animator] rootMotion clip=" + animUuid +
                             " read(rot,y,xz)=(" +
                             std::to_string(rootMotionRotation ? 1 : 0) + "," +
                             std::to_string(rootMotionPositionY ? 1 : 0) + "," +
                             std::to_string(rootMotionPositionXZ ? 1 : 0) + ")" +
                             " clip(rot,y,xz)=(" +
                             std::to_string(clip->getRootMotionRotation() ? 1 : 0) + "," +
                             std::to_string(clip->getRootMotionPositionY() ? 1 : 0) + "," +
                             std::to_string(clip->getRootMotionPositionXZ() ? 1 : 0) + ")");

            // Compensate for unit-scale differences between the animation asset
            // and the mesh it is bound to. Both are imported independently and
            // may use different scaleFactor settings; without this, a clip
            // imported at scale 1.0 bound to a mesh imported at scale 0.02
            // produces wildly wrong translations and the mesh looks exploded.
            float meshScale = readMeshScaleFactor(mgr->projectPath, rootMesh->getRefName());
            float animScale = readMeshScaleFactor(mgr->projectPath, meshUuid);
            if (meshScale > 0.0f && animScale > 0.0f)
            {
                float ratio = meshScale / animScale;
                if (std::fabs(ratio - 1.0f) > 1e-5f)
                    clip->applyTranslationScale(ratio);
                std::string dbg = "[Animator] clip=" + animUuid +
                                  " tps=" + std::to_string(clip->getTicksPerSecond()) +
                                  " dur=" + std::to_string(clip->getDuration()) +
                                  " meshScale=" + std::to_string(meshScale) +
                                  " animScale=" + std::to_string(animScale) +
                                  " ratio=" + std::to_string(ratio);
                animatorDebugLog(dbg);
            }

            rt.ownedClips.push_back(clip);
            rt.clipForState[animUuid] = clip;
        }
        catch (const std::exception &)
        {
            // GLB without a skeletal clip — treat the state as unplayable.
        }
    }

    if (rt.clipForState.empty())
        return false;

    rt.rootMesh = rootMesh;
    rt.animator = new kAnimator(nullptr);

    // Build the bone-mask groups authored on this mesh (Mesh Inspector → Bone
    // Masks). States reference them by name to scale their regional influence.
    // A "rest of body" mask covers every bone no group owns so unweighted
    // regions keep being driven at full strength.
    {
        std::vector<BoneMaskGroup> authored = mgr->getMeshMaskGroups(rootMesh->getRefName());
        if (!authored.empty())
        {
            std::vector<std::string> groupedBones;
            for (const auto &g : authored)
            {
                auto mask = std::make_unique<kAnimationMask>(g.name);
                mask->buildFromBoneNames(g.bones, true);
                if (mask->empty())
                    continue; // group named no bone actually present on the rig

                rt.maskGroupIndex[g.name] = rt.maskGroups.size();
                rt.maskGroups.push_back(std::move(mask));
                for (const auto &b : g.bones)
                    groupedBones.push_back(b);
            }

            if (!rt.maskGroups.empty())
            {
                auto rest = std::make_unique<kAnimationMask>("__ungrouped");
                rest->buildFromMesh(rootMesh, true);
                for (const auto &b : groupedBones)
                    rest->setBoneEnabled(b, false);
                rt.restOfBodyMask = std::move(rest);
                rt.hasMaskGroups  = true;
            }
        }
    }

    // Scripts set animator controller variables through kAnimator; seed the
    // runtime values from the graph defaults here.
    for (const auto &v : rt.graph->variables)
        rt.animator->setVariable(v.name, v.defaultValue);

    // Enter a playable state immediately so the renderer never observes a
    // kAnimator whose currentAnimation is nullptr.
    AnimState *defaultState = findDefaultAnimatorState(*rt.graph);
    // Only plain clip states need the clip-availability fallback; a blend tree
    // has no single animationUuid and must be kept as the entry state.
    if (defaultState && defaultState->isState() &&
        rt.clipForState.count(defaultState->animationUuid) == 0)
    {
        for (auto &st : rt.graph->states)
            if (st.isState() && rt.clipForState.count(st.animationUuid))
            {
                defaultState = &st;
                break;
            }
    }
    if (!defaultState)
    {
        delete rt.animator;
        for (kSkeletalAnimation *clip : rt.ownedClips)
            delete clip;
        return false;
    }
    enterAnimatorState(rt, defaultState);

    // Attach the animator to EVERY mesh in the model, not only those whose
    // bone count is non-zero. The mesh the renderer actually draws (and the one
    // that carries the skinned geometry) can differ from the first mesh found,
    // and any mesh left without an animator renders in its bind pose — which
    // made the character appear completely frozen even though the animator was
    // computing a valid pose. kMesh::setAnimator() also flags the mesh (and its
    // child meshes) as skinned so the renderer uploads the bone matrices.
    std::vector<kMesh *> modelMeshes;
    collectBoneMeshes(rootMesh, modelMeshes);
    if (std::find(modelMeshes.begin(), modelMeshes.end(), rootMesh) == modelMeshes.end())
        modelMeshes.push_back(rootMesh);
    for (kMesh *m : modelMeshes)
        m->setAnimator(rt.animator);

    mgr->runtimeAnimators.push_back(std::move(rt));
    return true;
}

static void startAnimatorsRecursive(Manager *mgr, kObject *node)
{
    if (!node)
        return;
    if (!node->getAnimatorRef().empty())
        buildRuntimeAnimator(mgr, node);
    for (kObject *child : node->getChildren())
        startAnimatorsRecursive(mgr, child);
}

static void detachRuntimeAnimatorFromMesh(kMesh *mesh, kAnimator *animator)
{
    if (!mesh)
        return;
    if (mesh->getAnimator() == animator)
    {
        mesh->setAnimator(nullptr);
        mesh->setSkinned(false);
    }
    for (kObject *child : mesh->getChildren())
        if (child && child->getType() == NODE_TYPE_MESH)
            detachRuntimeAnimatorFromMesh(static_cast<kMesh *>(child), animator);
}

void Manager::startAnimators()
{
    stopAnimators();

    animatorDebugLog("[Animator] startAnimators: projectOpened=" + std::to_string(projectOpened ? 1 : 0));

    if (!projectOpened || !world)
        return;

    for (kScene *s : world->getScenes())
    {
        if (!s || !s->getRootNode())
            continue;
        for (kObject *child : s->getRootNode()->getChildren())
            startAnimatorsRecursive(this, child);
    }

    animatorDebugLog("[Animator] startAnimators done: runtimeCount=" + std::to_string(runtimeAnimators.size()));
}

void Manager::stopAnimators()
{
    for (auto &rt : runtimeAnimators)
    {
        if (rt.animator && rt.rootMesh)
            detachRuntimeAnimatorFromMesh(rt.rootMesh, rt.animator);
        delete rt.animator;
        for (kSkeletalAnimation *clip : rt.ownedClips)
            delete clip;
    }
    runtimeAnimators.clear();
}

void Manager::setRuntimeAnimatorVariable(const std::string &graphUuid,
                                         const std::string &name, float value)
{
    for (auto &rt : runtimeAnimators)
    {
        if (!rt.animator)
            continue;
        if (!graphUuid.empty() && (!rt.graph || rt.graph->uuid != graphUuid))
            continue;
        rt.animator->setVariable(name, value);
        rt.variables[name] = value;
    }
}

float Manager::getRuntimeAnimatorVariable(const std::string &graphUuid,
                                          const std::string &name, float fallback) const
{
    for (const auto &rt : runtimeAnimators)
    {
        if (!rt.animator)
            continue;
        if (!graphUuid.empty() && (!rt.graph || rt.graph->uuid != graphUuid))
            continue;
        return rt.animator->getVariable(name);
    }
    return fallback;
}

void Manager::stepAnimators(float dt)
{
    const float kAnimFps = 30.0f;
    // Tiny per-region coverage floor for blend-tree masks. A motion with mask
    // weight 0 never contributes, but a small floor keeps any region that its
    // covering motions momentarily weight at ~0 still driven, handing ownership
    // over continuously instead of popping to the bind pose.
    const float kRegionCoverageFloor = 1e-3f;

    for (auto &rt : runtimeAnimators)
    {
        if (!rt.animator)
            continue;

        // Advance any active cross-fade before evaluating state transitions so
        // a blend started this frame isn't advanced until the next one.
        if (rt.animator->isBlending())
            rt.animator->updateBlend(dt);

        AnimState *state = rt.graph->findState(rt.currentStateId);
        if (!state)
        {
            state = findDefaultAnimatorState(*rt.graph);
            if (!state)
                continue;
            enterAnimatorState(rt, state);
        }

        const bool isBlendTree = state->isBlendTree();

        // Playback state shared by the transition evaluation below.
        float stateSpeed = 1.0f;
        std::string clipUuid;
        kSkeletalAnimation *clip = nullptr;
        float animSeconds = 0.0f;

        if (isBlendTree)
        {
            // ---- Weighted multi-clip pose blending --------------------------
            // Every motion linked to a loaded clip contributes to the pose; the
            // weights come from the current value of the 1D axis / 2D plane.
            rt.blendStateTime   += dt;
            rt.stateTimeSeconds += dt;

            // A leftover cross-fade would fight the blended palette.
            if (rt.animator->isBlending())
                rt.animator->endBlend();

            const auto &vars = rt.animator->getVariables();
            auto varValue = [&vars](const std::string &name) -> float {
                auto it = vars.find(name);
                return it != vars.end() ? it->second : 0.0f;
            };
            const float paramX = varValue(state->blendParamX);
            const float paramY = varValue(state->blendParamY);

            // Diagnostic: log whenever the animator's blend parameters change so
            // it is clear whether the values stop updating (script/input) while
            // the pose stays on the previous motion (blend weights).
            {
                static float lastF = 1e9f, lastR = 1e9f;
                const float vf = rt.animator->getVariable("front");
                const float vr = rt.animator->getVariable("right");
                if (vf != lastF || vr != lastR)
                {
                    lastF = vf; lastR = vr;
                    std::ofstream f("D:\\Projects\\Kemena3D\\animator_debug.log", std::ios::app);
                    if (f.is_open())
                        f << "[Var] front=" << vf << " right=" << vr << std::endl;
                }
            }

            struct BlendMotion
            {
                const AnimBlendChild *child  = nullptr;
                kSkeletalAnimation   *clip   = nullptr;
                std::string           uuid;
                float                 weight = 0.0f;
            };

            std::vector<BlendMotion> motions;
            motions.reserve(state->blendChildren.size());
            for (const auto &c : state->blendChildren)
            {
                const std::string childAnim = rt.graph->blendChildAnimationUuid(c);
                if (childAnim.empty())
                    continue;
                auto cIt = rt.clipForState.find(childAnim);
                if (cIt == rt.clipForState.end() || !cIt->second)
                    continue;
                BlendMotion m;
                m.child = &c;
                m.clip  = cIt->second;
                m.uuid  = childAnim;
                motions.push_back(m);
            }

            if (motions.empty())
                continue; // no playable motion in this blend tree

            if (state->blendType == AnimBlendType::TwoD)
            {
                // Localised 2D blend: barycentric weights inside the triangle of
                // motions surrounding the parameter (or a blend along the nearest
                // motion pair when the parameter is outside the authored hull).
                // Only the motions that actually frame the parameter contribute,
                // so opposite-direction clips no longer cancel the pose out.
                std::vector<kblend::Point2> pts;
                pts.reserve(motions.size());
                for (const auto &m : motions)
                    pts.emplace_back(m.child->posX, m.child->posY);

                const std::vector<float> w = kblend::weights2D(pts, paramX, paramY);
                for (size_t i = 0; i < motions.size() && i < w.size(); ++i)
                    motions[i].weight = w[i];
            }
            else
            {
                // 1D: linear interpolation between the two motions bracketing the
                // parameter, clamping to the nearest motion outside the range.
                std::sort(motions.begin(), motions.end(),
                          [](const BlendMotion &a, const BlendMotion &b) {
                              return a.child->threshold < b.child->threshold;
                          });
                const size_t n = motions.size();
                if (paramX <= motions.front().child->threshold)
                {
                    motions.front().weight = 1.0f;
                }
                else if (paramX >= motions.back().child->threshold)
                {
                    motions.back().weight = 1.0f;
                }
                else
                {
                    for (size_t i = 0; i + 1 < n; ++i)
                    {
                        const float t0 = motions[i].child->threshold;
                        const float t1 = motions[i + 1].child->threshold;
                        if (paramX >= t0 && paramX <= t1)
                        {
                            const float f = (t1 - t0 > 1e-6f) ? (paramX - t0) / (t1 - t0) : 0.0f;
                            motions[i].weight     = 1.0f - f;
                            motions[i + 1].weight = f;
                            break;
                        }
                    }
                }
            }

            // "Instant" blending snaps to the single dominant motion instead of
            // weighting the surrounding ones; "Cross Fade" (the default) keeps
            // the weighted blend. When Cross Fade also carries a blendDuration,
            // the weights are eased toward their targets so a parameter jump
            // glides across instead of popping (blendDuration 0 keeps the old
            // instant-weighting behaviour).
            if (state->blendMode == AnimBlendMode::Instant && motions.size() > 1)
            {
                size_t dominantIdx = 0;
                for (size_t i = 1; i < motions.size(); ++i)
                    if (motions[i].weight > motions[dominantIdx].weight)
                        dominantIdx = i;
                for (size_t i = 0; i < motions.size(); ++i)
                    motions[i].weight = (i == dominantIdx) ? 1.0f : 0.0f;
            }
            else if (state->blendMode == AnimBlendMode::CrossFade &&
                     state->blendDuration > 0.01f)
            {
                if (rt.blendSmoothStateId != state->id)
                {
                    // First frame in this blend tree: settle on the target
                    // weights so entering the state never lags behind.
                    rt.blendSmoothStateId = state->id;
                    rt.blendSmoothWeights.clear();
                    for (const auto &m : motions)
                        rt.blendSmoothWeights[m.uuid] = m.weight;
                }
                else
                {
                    const float t = std::min(1.0f, dt / state->blendDuration);
                    float sum = 0.0f;
                    for (auto &m : motions)
                    {
                        auto it = rt.blendSmoothWeights.find(m.uuid);
                        const float current = (it != rt.blendSmoothWeights.end()) ? it->second : 0.0f;
                        const float eased   = current + (m.weight - current) * t;
                        rt.blendSmoothWeights[m.uuid] = eased;
                        m.weight = eased;
                        sum += eased;
                    }
                    // Renormalise so the eased weights stay a convex blend.
                    if (sum > 1e-5f)
                        for (auto &m : motions)
                            m.weight /= sum;
                }
            }

            // Advance each motion's own clip time and build the weighted samples.
            // Every motion's clock is advanced (including ones whose blend weight
            // is 0) so a region whose weighted motions momentarily fall to zero
            // can still be driven by a covering motion at the correct time.
            std::vector<kPoseSample> samples;
            samples.reserve(motions.size() * 2);
            std::vector<float> motionTicks(motions.size(), 0.0f);
            for (size_t mi = 0; mi < motions.size(); ++mi)
            {
                const BlendMotion &m = motions[mi];

                auto frameIt = rt.clipFrames.find(m.uuid);
                const float sFrame = (frameIt != rt.clipFrames.end()) ? frameIt->second.first : 0.0f;
                const float eFrame = (frameIt != rt.clipFrames.end()) ? frameIt->second.second : 0.0f;
                const float mStart = sFrame / kAnimFps;
                // The .animation frame range can exceed the imported clip's own
                // length (e.g. an endFrame authored against the source's frame
                // count). Clamp the loop window to the clip duration so a motion
                // loops continuously instead of playing once then freezing on
                // its last keyframe.
                float mEnd = eFrame / kAnimFps;
                const float clipDurSec = (m.clip->getTicksPerSecond() > 1e-3f)
                                             ? (m.clip->getDuration() / m.clip->getTicksPerSecond())
                                             : 0.0f;
                if (clipDurSec > 1e-4f && mEnd > clipDurSec)
                    mEnd = clipDurSec;
                if (mEnd <= mStart)
                    mEnd = mStart + clipDurSec;

                float sec = mStart + rt.blendStateTime * m.child->speed;
                if (state->loop)
                {
                    const float dur = mEnd - mStart;
                    if (dur > 1e-4f)
                        sec = mStart + std::fmod(sec - mStart, dur);
                }
                else if (sec >= mEnd)
                {
                    sec = mEnd;
                }
                motionTicks[mi] = sec * m.clip->getTicksPerSecond();

                // Each motion carries its own Mask Weights; when a motion defines
                // none, fall back to the blend-tree node's weights so older files
                // keep their previous per-region behaviour. Blend-tree motions use
                // region-participation semantics with a small coverage floor: a
                // mask weight of 0 never contributes to the region, and the floor
                // keeps a region whose weighted motions reach ~0 driven and hands
                // ownership over continuously (no bind-pose pop).
                const std::vector<AnimMaskWeight> &motionMasks =
                    !m.child->maskWeights.empty() ? m.child->maskWeights : state->maskWeights;
                appendMaskedSamples(rt, motionMasks, m.clip, motionTicks[mi], m.weight,
                                    samples, /*regionParticipation=*/true,
                                    /*participationFloor=*/kRegionCoverageFloor);
            }

            if (samples.empty())
                continue;

            // Pick the clip the animator points at (keeps its current clip
            // non-null for the renderer and resolves the root-motion bone).
            // The root *displacement* is no longer read from this single clip —
            // calculateBlendedBoneTransform() now combines every motion's root
            // delta by blend weight, so diagonal moves drive both axes and the
            // motion fades out together with the pose instead of lingering on
            // the last root-bearing clip. setBlendRootSource() switches the
            // source without resetting time or popping the pose.
            //
            // It is derived from the real blend weights (not the sample list) so
            // the coverage-floor samples can never steer root motion.
            kSkeletalAnimation *dominant     = nullptr;
            kSkeletalAnimation *rootClip     = nullptr;
            float               dominantTime = 0.0f;
            float               rootTime     = 0.0f;
            float               bestWeight   = -1.0f;
            float               bestRootW    = -1.0f;
            for (size_t mi = 0; mi < motions.size(); ++mi)
            {
                if (motions[mi].weight <= 1e-5f)
                    continue;
                kSkeletalAnimation *clip = motions[mi].clip;
                if (motions[mi].weight > bestWeight)
                {
                    bestWeight   = motions[mi].weight;
                    dominant     = clip;
                    dominantTime = motionTicks[mi];
                }
                const bool hasRoot = clip->getRootMotionRotation() ||
                                     clip->getRootMotionPositionY() ||
                                     clip->getRootMotionPositionXZ();
                if (hasRoot && motions[mi].weight > bestRootW)
                {
                    bestRootW = motions[mi].weight;
                    rootClip  = clip;
                    rootTime  = motionTicks[mi];
                }
            }
            if (rootClip != nullptr)
                rt.animator->setBlendRootSource(rootClip, rootTime);
            else if (dominant != nullptr)
                rt.animator->setBlendRootSource(dominant, dominantTime);

            // Any sample's clip resolves the shared skeleton root; rest-pose
            // samples (weighted masking) carry no animation and are skipped.
            kSkeletalAnimation *poseSource = nullptr;
            for (const kPoseSample &s : samples)
                if (s.animation != nullptr) { poseSource = s.animation; break; }

            try
            {
                if (poseSource != nullptr)
                {
                    const kNodeData &root = poseSource->getRootNode();
                    rt.animator->calculateBlendedBoneTransform(samples, &root, kMat4(1.0f));
                }
            }
            catch (const std::exception &)
            {
                // Keep the last successfully computed pose.
            }

            // Blend trees gate their own transitions on elapsed time.
            animSeconds = rt.stateTimeSeconds;
        }
        else
        {
            // ---- Single-clip playback ---------------------------------------
            rt.blendStateTime      = 0.0f;
            rt.blendSmoothStateId  = -1; // leave any blend-tree easing behind
            rt.blendSmoothWeights.clear();
            clipUuid = animatorStateClipUuid(rt, state, &stateSpeed);

            auto clipIt = rt.clipForState.find(clipUuid);
            if (clipIt == rt.clipForState.end() || !clipIt->second)
                continue;
            clip = clipIt->second;

            auto frameIt = rt.clipFrames.find(clipUuid);
            float startFrame = (frameIt != rt.clipFrames.end()) ? frameIt->second.first : 0.0f;
            float endFrame   = (frameIt != rt.clipFrames.end()) ? frameIt->second.second : 0.0f;

            float startSec = startFrame / kAnimFps;
            float endSec   = endFrame / kAnimFps;
            // Clamp to the clip's real length so the state loops instead of
            // freezing once the pose passes the last keyframe.
            const float clipDurSec = (clip->getTicksPerSecond() > 1e-3f)
                                         ? (clip->getDuration() / clip->getTicksPerSecond())
                                         : 0.0f;
            if (clipDurSec > 1e-4f && endSec > clipDurSec)
                endSec = clipDurSec;
            if (endSec <= startSec)
                endSec = startSec + clipDurSec;

            rt.stateTimeSeconds += dt;
            animSeconds = startSec + rt.stateTimeSeconds * stateSpeed;

            if (state->loop)
            {
                float dur = endSec - startSec;
                if (dur > 1e-4f)
                    animSeconds = startSec + std::fmod(animSeconds - startSec, dur);
            }
            else if (animSeconds >= endSec)
            {
                animSeconds = endSec;
            }
        }

        AnimTransition *firedTrans = nullptr;
        AnimState *next = evaluateAnimatorTransitions(rt, state, animSeconds, &firedTrans);
        if (next)
        {
            // A blend tree has no single source clip, so a transition out of one
            // is applied as an instant switch (no cross-fade).
            kSkeletalAnimation *fromClip = clip;
            const float fromTicks = (clip != nullptr)
                                        ? animSeconds * clip->getTicksPerSecond()
                                        : 0.0f;

            enterAnimatorState(rt, next);
            state = next;
            rt.blendStateTime  = 0.0f;

            clipUuid = animatorStateClipUuid(rt, state, &stateSpeed);
            auto clipIt = rt.clipForState.find(clipUuid);
            if (clipIt == rt.clipForState.end() || !clipIt->second)
                continue;
            clip = clipIt->second;

            auto frameIt = rt.clipFrames.find(clipUuid);
            float startFrame = (frameIt != rt.clipFrames.end()) ? frameIt->second.first : 0.0f;
            animSeconds = startFrame / kAnimFps;

            // Honour the transition's blend settings: cross-fade over
            // blendDuration seconds (the editor default), or snap instantly when
            // the transition uses AnimBlendMode::Instant / a zero duration.
            const bool crossFade = firedTrans &&
                                   firedTrans->blendMode == AnimBlendMode::CrossFade &&
                                   firedTrans->blendDuration > 0.01f &&
                                   !state->isBlendTree() &&
                                   fromClip != nullptr && fromClip != clip;
            if (crossFade)
            {
                const float toTicks = animSeconds * clip->getTicksPerSecond();
                rt.animator->beginBlend(fromClip, fromTicks, clip, toTicks,
                                        firedTrans->blendDuration);
            }
        }

        // A blend tree's pose was already written above; only single-clip states
        // compute their pose here.
        if (!state->isBlendTree())
        {
            float ticks = animSeconds * clip->getTicksPerSecond();

            if (rt.hasMaskGroups && !state->maskWeights.empty())
            {
                // Weighted masking routes this state through the blended-pose
                // pass so per-region weights (blend toward rest) take effect.
                std::vector<kPoseSample> samples;
                samples.reserve(rt.maskGroups.size() * 2 + 1);
                appendMaskedSamples(rt, state->maskWeights, clip, ticks, 1.0f, samples);
                rt.animator->setBlendRootSource(clip, ticks);

                try
                {
                    const kNodeData &root = clip->getRootNode();
                    rt.animator->calculateBlendedBoneTransform(samples, &root, kMat4(1.0f));
                }
                catch (const std::exception &)
                {
                    // Keep the last successfully computed pose.
                }
            }
            else
            {
                rt.animator->setCurrentTime(ticks);

                try
                {
                    const kNodeData &root = clip->getRootNode();
                    rt.animator->calculateBoneTransform(&root, kMat4(1.0f));
                }
                catch (const std::exception &)
                {
                    // Keep the last successfully computed pose.
                }
            }

            {
                static int dbg = 0;
                if (dbg < 10 || (dbg % 120 == 0))
                {
                    // Diagnostic: report whether the pose actually reached the mesh.
                    int nonIdentity = 0;
                    kVec3 sample(0.0f);
                    const auto &finalMats = rt.animator->getFinalBoneMatrices();
                    for (const kMat4 &m : finalMats)
                    {
                        kVec3 t = kVec3(m[3][0], m[3][1], m[3][2]);
                        bool moved = std::fabs(t.x) > 1e-5f || std::fabs(t.y) > 1e-5f ||
                                     std::fabs(t.z) > 1e-5f;
                        if (moved)
                        {
                            nonIdentity++;
                            if (nonIdentity == 1)
                                sample = t;
                        }
                    }
                    // NOTE: do NOT call getRootMotionDeltaPosition()/Rotation() here
                    // — they consume the accumulator and would steal deltas from
                    // scripts. Only the flags and resolved root bone are logged.
                    std::string msg = "[Animator] step dt=" + std::to_string(dt) +
                                      " stateTime=" + std::to_string(rt.stateTimeSeconds) +
                                      " animSec=" + std::to_string(animSeconds) +
                                      " ticks=" + std::to_string(ticks) +
                                      " tps=" + std::to_string(clip->getTicksPerSecond()) +
                                      " skinned=" + std::to_string(rt.rootMesh && rt.rootMesh->getSkinned() ? 1 : 0) +
                                      " animator=" + std::to_string(rt.rootMesh && rt.rootMesh->getAnimator() ? 1 : 0) +
                                      " nonIdentityBones=" + std::to_string(nonIdentity) +
                                      " sample=(" + std::to_string(sample.x) + "," +
                                                    std::to_string(sample.y) + "," +
                                                    std::to_string(sample.z) + ")" +
                                      " rootMotion=" + std::to_string(rt.animator->isRootMotionActive() ? 1 : 0) +
                                      " rmBone='" + rt.animator->getResolvedRootBoneName() + "'" +
                                      " rm(rot,y,xz)=(" +
                                      std::to_string(rt.animator->getRootMotionRotation() ? 1 : 0) + "," +
                                      std::to_string(rt.animator->getRootMotionPositionY() ? 1 : 0) + "," +
                                      std::to_string(rt.animator->getRootMotionPositionXZ() ? 1 : 0) + ")";
                    animatorDebugLog(msg);
                }
                dbg++;
            }
        }
    }
}

kShader *Manager::getScreenPostShader()
{
    static kShader *shader = nullptr;
    if (shader == nullptr && getAssetManager() != nullptr)
        shader = getAssetManager()->loadGlslFromResource("SHADER_SCREEN_SPACE");
    return shader;
}

kShader *Manager::getWorldUiShader()
{
    static kShader *shader = nullptr;
    if (shader == nullptr && getAssetManager() != nullptr)
        shader = getAssetManager()->loadGlslFromResource("SHADER_WORLD_UI");
    return shader;
}

void Manager::saveScreenEffectsSettings(const kRenderer::kScreenPostSettings &settings)
{
    if (!projectOpened || projectPath.empty())
        return;

    std::error_code ec;
    fs::path dir = projectPath / "Config";
    fs::create_directories(dir, ec);

    nlohmann::json j = {
        {"ssao", settings.ssao}, {"ssr", settings.ssr},
        {"ssrPlanarReflection", settings.ssrPlanarReflection}, {"ssgi", settings.ssgi},
        {"hdr", settings.hdr}, {"exposure", settings.exposure},
        {"ssaoRadius", settings.ssaoRadius}, {"ssaoIntensity", settings.ssaoIntensity},
        {"ssrMaxDistance", settings.ssrMaxDistance}, {"ssrSteps", settings.ssrSteps},
        {"ssgiRadius", settings.ssgiRadius}, {"ssgiIntensity", settings.ssgiIntensity}};

    std::ofstream out(dir / "screen_effects.json", std::ios::trunc);
    if (out.is_open())
        out << j.dump(2) << std::endl;
}

bool Manager::loadScreenEffectsSettings(kRenderer::kScreenPostSettings &settings)
{
    if (!projectOpened || projectPath.empty())
        return false;

    std::ifstream in(projectPath / "Config" / "screen_effects.json");
    if (!in.is_open())
        return false;

    nlohmann::json j;
    try { in >> j; } catch (...) { return false; }
    if (!j.is_object())
        return false;

    settings.ssao = j.value("ssao", settings.ssao);
    settings.ssr = j.value("ssr", settings.ssr);
    settings.ssrPlanarReflection = j.value("ssrPlanarReflection", settings.ssrPlanarReflection);
    settings.ssgi = j.value("ssgi", settings.ssgi);
    settings.hdr = j.value("hdr", settings.hdr);
    settings.exposure = j.value("exposure", settings.exposure);
    settings.ssaoRadius = j.value("ssaoRadius", settings.ssaoRadius);
    settings.ssaoIntensity = j.value("ssaoIntensity", settings.ssaoIntensity);
    settings.ssrMaxDistance = j.value("ssrMaxDistance", settings.ssrMaxDistance);
    settings.ssrSteps = j.value("ssrSteps", settings.ssrSteps);
    settings.ssgiRadius = j.value("ssgiRadius", settings.ssgiRadius);
    settings.ssgiIntensity = j.value("ssgiIntensity", settings.ssgiIntensity);
    return true;
}

// ===========================================================================
// Static lighting / probes
// ===========================================================================

namespace
{
    void lightingRefreshTransforms(kObject *node)
    {
        if (!node)
            return;
        node->calculateModelMatrix();
        for (kObject *child : node->getChildren())
            lightingRefreshTransforms(child);
    }

    void lightingCollectMeshes(kObject *node, std::vector<kMesh *> &out)
    {
        if (!node || !node->getActive())
            return;
        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            if (mesh->getVisible())
                out.push_back(mesh);
        }
        for (kObject *child : node->getChildren())
            lightingCollectMeshes(child, out);
    }

    void lightingCollectProbes(kObject *node, std::vector<kLightProbe *> &light,
                               std::vector<kReflectionProbe *> &reflection)
    {
        if (!node)
            return;
        if (kLightProbe *probe = dynamic_cast<kLightProbe *>(node))
            light.push_back(probe);
        else if (kReflectionProbe *probe = dynamic_cast<kReflectionProbe *>(node))
            reflection.push_back(probe);
        for (kObject *child : node->getChildren())
            lightingCollectProbes(child, light, reflection);
    }

    kReflectionProbeGroup *lightingReflectionProbeGroupFor(kReflectionProbe *probe)
    {
        if (!probe)
            return nullptr;
        for (kObject *node = probe->getParent(); node != nullptr; node = node->getParent())
        {
            if (kReflectionProbeGroup *group = dynamic_cast<kReflectionProbeGroup *>(node))
                return group;
        }
        return nullptr;
    }

    void lightingCollectMeshesAll(kObject *node, std::vector<kMesh *> &out)
    {
        if (!node)
            return;
        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
            out.push_back(mesh);
        for (kObject *child : node->getChildren())
            lightingCollectMeshesAll(child, out);
    }

    bool lightingMeshWorldBounds(kMesh *mesh, kVec3 &bmin, kVec3 &bmax)
    {
        if (!mesh)
            return false;
        const std::vector<kVec3> &vertices = mesh->getVerticesRef();
        if (vertices.empty())
            return false;
        const kMat4 world = mesh->getModelMatrixWorld();
        bmin = kVec3(1e30f);
        bmax = kVec3(-1e30f);
        for (const kVec3 &v : vertices)
        {
            const kVec4 wp = world * kVec4(v, 1.0f);
            const kVec3 p(wp.x, wp.y, wp.z);
            bmin = glm::min(bmin, p);
            bmax = glm::max(bmax, p);
        }
        return true;
    }

    void lightingGroupBoxWorld(kObject *group, kVec3 &bmin, kVec3 &bmax)
    {
        if (!group)
        {
            bmin = bmax = kVec3(0.0f);
            return;
        }
        const kMat4 world = group->getModelMatrixWorld();
        bmin = kVec3(1e30f);
        bmax = kVec3(-1e30f);
        for (int ix = 0; ix < 2; ++ix)
            for (int iy = 0; iy < 2; ++iy)
                for (int iz = 0; iz < 2; ++iz)
                {
                    const kVec3 local(ix ? 0.5f : -0.5f,
                                      iy ? 0.5f : -0.5f,
                                      iz ? 0.5f : -0.5f);
                    const kVec4 wp = world * kVec4(local, 1.0f);
                    bmin = glm::min(bmin, kVec3(wp.x, wp.y, wp.z));
                    bmax = glm::max(bmax, kVec3(wp.x, wp.y, wp.z));
                }
    }

    float lightingDistancePointAABB(const kVec3 &p, const kVec3 &bmin, const kVec3 &bmax)
    {
        const kVec3 q(glm::clamp(p.x, bmin.x, bmax.x),
                      glm::clamp(p.y, bmin.y, bmax.y),
                      glm::clamp(p.z, bmin.z, bmax.z));
        return glm::length(p - q);
    }

    bool lightingInsideAABB(const kVec3 &p, const kVec3 &bmin, const kVec3 &bmax)
    {
        return p.x >= bmin.x && p.x <= bmax.x &&
               p.y >= bmin.y && p.y <= bmax.y &&
               p.z >= bmin.z && p.z <= bmax.z;
    }

    void lightingPushChildCommand(Manager *mgr, kObject *child, kScene *scene)
    {
        if (!mgr || !child || !scene || !child->getParent())
            return;
        auto cmd = std::make_unique<InstantiateCommand>();
        cmd->manager = mgr;
        cmd->root = child;
        cmd->parent = child->getParent();
        cmd->scene = scene;
        cmd->nextSibling = nullptr;
        cmd->attached = true;
        cmd->ownsSubtree = false;
        mgr->undoRedo.push(std::move(cmd));
    }

    kString lightingTimestamp()
    {
        const std::time_t t = std::time(nullptr);
        std::tm tmValue{};
#ifdef _WIN32
        localtime_s(&tmValue, &t);
#else
        localtime_r(&t, &tmValue);
#endif
        std::ostringstream ss;
        ss << std::put_time(&tmValue, "%Y-%m-%d %H:%M:%S");
        return ss.str();
    }

}

void Manager::ensureLightingSettingsLoaded()
{
    if (!projectOpened || projectPath.empty())
        return;

    const kString project = projectPath.string();
    if (lightingSettingsLoaded && lightingSettingsProject == project)
        return;

    lightingSettings = LightingBakeSettings{};
    const fs::path settingsPath = projectPath / "Config" / "lighting_settings.json";
    if (fs::exists(settingsPath))
    {
        std::ifstream in(settingsPath);
        if (in.is_open())
        {
            nlohmann::json j;
            try { in >> j; } catch (...) { j = nlohmann::json::object(); }
            if (j.is_object())
            {
                {
                    int res = std::clamp(j.value("lightmap_resolution", lightingSettings.lightmapResolution),
                                         32, 4096);
                    int snapped = 32;
                    while (snapped < res && snapped < 4096)
                        snapped <<= 1;
                    if (res > 32 && (snapped - res) > (res - (snapped >> 1)))
                        snapped >>= 1;
                    lightingSettings.lightmapResolution = snapped;
                }
                lightingSettings.lightmapSamples = j.value("lightmap_samples", lightingSettings.lightmapSamples);
                lightingSettings.lightBounces = j.value("light_bounces", lightingSettings.lightBounces);
                lightingSettings.lightmapDenoiser = std::clamp(
                    j.value("lightmap_denoiser", lightingSettings.lightmapDenoiser), 0, 7);
                lightingSettings.bakeDevice = std::clamp(
                    j.value("bake_device", lightingSettings.bakeDevice), 0, 1);
                lightingSettings.bakeLightmaps = j.value("bake_lightmaps", lightingSettings.bakeLightmaps);
                lightingSettings.bakeLightProbes = j.value("bake_light_probes", lightingSettings.bakeLightProbes);
                lightingSettings.bakeReflectionProbes = j.value("bake_reflection_probes", lightingSettings.bakeReflectionProbes);
                lightingSettings.lightProbeSpacing = j.value("light_probe_spacing", lightingSettings.lightProbeSpacing);
                lightingSettings.lightProbeSamples = j.value("light_probe_samples", lightingSettings.lightProbeSamples);
                lightingSettings.reflectionProbeSpacing = j.value("reflection_probe_spacing", lightingSettings.reflectionProbeSpacing);
                {
                    int res = std::clamp(j.value("reflection_probe_resolution",
                                                 lightingSettings.reflectionProbeResolution),
                                         32, 4096);
                    int snapped = 32;
                    while (snapped < res && snapped < 4096)
                        snapped <<= 1;
                    if (res > 32 && (snapped - res) > (res - (snapped >> 1)))
                        snapped >>= 1;
                    lightingSettings.reflectionProbeResolution = snapped;
                }
            }
        }
    }

    lightingSettingsProject = project;
    lightingSettingsLoaded = true;
    if (lightingCacheProject != project)
        lightingCacheLoaded = false;
}

void Manager::saveLightingSettings()
{
    if (!projectOpened || projectPath.empty())
        return;

    const fs::path settingsPath = projectPath / "Config" / "lighting_settings.json";
    std::error_code ec;
    fs::create_directories(settingsPath.parent_path(), ec);
    nlohmann::json j;
    j["lightmap_resolution"] = lightingSettings.lightmapResolution;
    j["lightmap_samples"] = lightingSettings.lightmapSamples;
    j["light_bounces"] = lightingSettings.lightBounces;
    j["lightmap_denoiser"] = lightingSettings.lightmapDenoiser;
    j["bake_device"] = lightingSettings.bakeDevice;
    j["bake_lightmaps"] = lightingSettings.bakeLightmaps;
    j["bake_light_probes"] = lightingSettings.bakeLightProbes;
    j["bake_reflection_probes"] = lightingSettings.bakeReflectionProbes;
    j["light_probe_spacing"] = lightingSettings.lightProbeSpacing;
    j["light_probe_samples"] = lightingSettings.lightProbeSamples;
    j["reflection_probe_spacing"] = lightingSettings.reflectionProbeSpacing;
    j["reflection_probe_resolution"] = lightingSettings.reflectionProbeResolution;
    std::ofstream out(settingsPath);
    if (out.is_open())
        out << j.dump(4);
    lightingSettingsProject = projectPath.string();
    lightingSettingsLoaded = true;
}

void Manager::loadLightingCache()
{
    lightingLightmapCache.clear();
    lightingLightProbeCache.clear();
    lightingReflectionProbeCache.clear();
    lightingLastBake.clear();
    lightingCacheProject = projectOpened ? projectPath.string() : kString();
    lightingCacheLoaded = true;

    if (!projectOpened || projectPath.empty())
        return;

    const fs::path cachePath = projectPath / "Library" / "Lighting" / "cache.json";
    if (!fs::exists(cachePath))
        return;

    std::ifstream in(cachePath);
    if (!in.is_open())
        return;

    nlohmann::json j;
    try { in >> j; } catch (...) { return; }
    if (!j.is_object())
        return;

    lightingLastBake = j.value("last_bake", std::string(""));

    if (j.contains("lightmaps") && j["lightmaps"].is_array())
    {
        for (const auto &lm : j["lightmaps"])
        {
            LightingLightmapCacheEntry e;
            e.key = lm.value("key", std::string(""));
            e.file = lm.value("file", std::string(""));
            e.width = lm.value("width", 0);
            e.height = lm.value("height", 0);
            e.scale = lm.value("scale", 1.0f);
            if (lm.contains("uv_scale") && lm["uv_scale"].is_array() && lm["uv_scale"].size() >= 2)
                e.uvScale = kVec2(lm["uv_scale"][0].get<float>(), lm["uv_scale"][1].get<float>());
            if (lm.contains("uv_offset") && lm["uv_offset"].is_array() && lm["uv_offset"].size() >= 2)
                e.uvOffset = kVec2(lm["uv_offset"][0].get<float>(), lm["uv_offset"][1].get<float>());
            e.usePrimaryUV = lm.value("use_primary_uv", false);
            e.meshUuid = lm.value("mesh_uuid", std::string(""));
            e.meshName = lm.value("mesh_name", std::string(""));
            if (!e.key.empty() && !e.file.empty())
                lightingLightmapCache.push_back(std::move(e));
        }
    }

    if (j.contains("light_probes") && j["light_probes"].is_array())
    {
        for (const auto &lp : j["light_probes"])
        {
            LightingLightProbeCacheEntry e;
            e.uuid = lp.value("uuid", std::string(""));
            e.name = lp.value("name", std::string(""));
            if (lp.contains("irradiance") && lp["irradiance"].is_array() && lp["irradiance"].size() >= 3)
                e.irradiance = kVec3(lp["irradiance"][0].get<float>(),
                                     lp["irradiance"][1].get<float>(),
                                     lp["irradiance"][2].get<float>());
            if (!e.uuid.empty())
                lightingLightProbeCache.push_back(std::move(e));
        }
    }

    if (j.contains("reflection_probes") && j["reflection_probes"].is_array())
    {
        for (const auto &rp : j["reflection_probes"])
        {
            LightingReflectionProbeCacheEntry e;
            e.uuid = rp.value("uuid", std::string(""));
            e.name = rp.value("name", std::string(""));
            e.fileBase = rp.value("file_base", std::string(""));
            e.resolution = rp.value("resolution", 0);
            if (!e.uuid.empty())
                lightingReflectionProbeCache.push_back(std::move(e));
        }
    }

    lightingLightmapCount = (int)lightingLightmapCache.size();
    lightingLightProbeCount = (int)lightingLightProbeCache.size();
    lightingReflectionProbeCount = (int)lightingReflectionProbeCache.size();
}

void Manager::saveLightingCache()
{
    if (!projectOpened || projectPath.empty())
        return;

    const fs::path dir = projectPath / "Library" / "Lighting";
    std::error_code ec;
    fs::create_directories(dir, ec);

    nlohmann::json j;
    j["version"] = 1;
    j["last_bake"] = lightingLastBake;
    j["lightmaps"] = nlohmann::json::array();
    for (const LightingLightmapCacheEntry &e : lightingLightmapCache)
    {
        j["lightmaps"].push_back({
            {"key", e.key}, {"file", e.file},
            {"width", e.width}, {"height", e.height}, {"scale", e.scale},
            {"uv_scale", {e.uvScale.x, e.uvScale.y}},
            {"uv_offset", {e.uvOffset.x, e.uvOffset.y}},
            {"use_primary_uv", e.usePrimaryUV},
            {"mesh_uuid", e.meshUuid}, {"mesh_name", e.meshName}});
    }
    j["light_probes"] = nlohmann::json::array();
    for (const LightingLightProbeCacheEntry &e : lightingLightProbeCache)
    {
        j["light_probes"].push_back({
            {"uuid", e.uuid}, {"name", e.name},
            {"irradiance", {e.irradiance.x, e.irradiance.y, e.irradiance.z}}});
    }
    j["reflection_probes"] = nlohmann::json::array();
    for (const LightingReflectionProbeCacheEntry &e : lightingReflectionProbeCache)
    {
        j["reflection_probes"].push_back({
            {"uuid", e.uuid}, {"name", e.name},
            {"file_base", e.fileBase}, {"resolution", e.resolution}});
    }

    std::ofstream out(dir / "cache.json");
    if (out.is_open())
        out << j.dump(4);

    lightingCacheLoaded = true;
    lightingCacheProject = projectPath.string();
}

void Manager::refreshLightingCacheInfo()
{
    if (!projectOpened || projectPath.empty())
    {
        lightingLightmapCount = lightingLightProbeCount = lightingReflectionProbeCount = 0;
        lightingCacheBytes = 0;
        return;
    }

    if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
        loadLightingCache();

    lightingLightmapCount = (int)lightingLightmapCache.size();
    lightingLightProbeCount = (int)lightingLightProbeCache.size();
    lightingReflectionProbeCount = (int)lightingReflectionProbeCache.size();
    lightingCacheBytes = 0;
    const fs::path dir = projectPath / "Library" / "Lighting";
    std::error_code ec;
    if (fs::exists(dir, ec))
    {
        for (fs::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec))
        {
            if (ec)
                break;
            if (it->is_regular_file(ec))
                lightingCacheBytes += it->file_size(ec);
        }
    }
}

bool Manager::applyLightingCacheToScene()
{
    if (!projectOpened || scene == nullptr || projectPath.empty())
        return false;

    if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
        loadLightingCache();

    kAssetManager *am = getAssetManager();
    if (!am || lightingLightmapCache.empty() && lightingLightProbeCache.empty() &&
        lightingReflectionProbeCache.empty())
        return false;

    assignLightingCacheKeys(scene);

    std::map<kString, const LightingLightmapCacheEntry *> lightmapByKey;
    for (const LightingLightmapCacheEntry &e : lightingLightmapCache)
        lightmapByKey[e.key] = &e;
    std::map<kString, const LightingLightProbeCacheEntry *> lightProbeByUuid;
    for (const LightingLightProbeCacheEntry &e : lightingLightProbeCache)
        lightProbeByUuid[e.uuid] = &e;
    std::map<kString, const LightingReflectionProbeCacheEntry *> reflectionByUuid;
    for (const LightingReflectionProbeCacheEntry &e : lightingReflectionProbeCache)
        reflectionByUuid[e.uuid] = &e;

    bool applied = false;
    std::function<void(kObject *)> applyRec = [&](kObject *node)
    {
        if (!node)
            return;
        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            const kString &key = mesh->getLightmapCacheKey();
            auto it = lightmapByKey.find(key);
            if (it != lightmapByKey.end())
            {
                const fs::path imagePath = projectPath / it->second->file;
                if (fs::exists(imagePath))
                {
                    kTexture2D *tex = am->loadTexture2D(imagePath.string(), "lightmap",
                                                        kTextureFormat::TEX_FORMAT_SRGBA);
                    if (tex)
                    {
                        mesh->setLightmapTexture(tex);
                        mesh->setLightmapFile(it->second->file);
                        mesh->setLightmapScale(it->second->scale);
                        mesh->setLightmapUVTransform(it->second->uvScale, it->second->uvOffset);
                        mesh->setLightmapUsePrimaryUV(it->second->usePrimaryUV);
                        applied = true;
                    }
                }
            }
        }
        else if (kLightProbe *probe = dynamic_cast<kLightProbe *>(node))
        {
            auto it = lightProbeByUuid.find(probe->getUuid());
            if (it != lightProbeByUuid.end())
            {
                probe->setBakedIrradiance(it->second->irradiance);
                probe->setBaked(true);
                applied = true;
            }
        }
        else if (kReflectionProbe *probe = dynamic_cast<kReflectionProbe *>(node))
        {
            auto it = reflectionByUuid.find(probe->getUuid());
            if (it != reflectionByUuid.end() && !it->second->fileBase.empty())
            {
                const fs::path base = projectPath / it->second->fileBase;
                kTextureCube *cube = am->loadTextureCube(
                    base.string() + "_px.png", base.string() + "_nx.png",
                    base.string() + "_py.png", base.string() + "_ny.png",
                    base.string() + "_pz.png", base.string() + "_nz.png",
                    "reflection_probe");
                if (cube)
                {
                    probe->setBakedCubemap(cube, it->second->fileBase);
                    applied = true;
                }
            }
        }
        for (kObject *child : node->getChildren())
            applyRec(child);
    };
    applyRec(scene->getRootNode());
    return applied;
}

void Manager::createLightProbeGroup()
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    ensureLightingSettingsLoaded();
    kLightProbeGroup *group = new kLightProbeGroup();
    group->setName("Light Probe Group");
    group->setScaleForced(kVec3(10.0f, 10.0f, 10.0f));
    group->setProbeSize(lightingSettings.lightProbeSpacing);
    s->addObject(group);
    kString uuid = group->getUuid();

    finishCreate(this, group, s, [this, s, group, uuid]()
                 {
        s->removeObject(group);
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == group) selectedObject = nullptr;
        if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, group, uuid]()
                 {
        s->addObject(group, uuid);
        selectedObject = group;
        selectObject(uuid, true);
        if (panelHierarchy) panelHierarchy->refreshList(); });
}

void Manager::createReflectionProbeGroup()
{
    kScene *s = getCreationScene();
    if (!s)
        return;

    ensureLightingSettingsLoaded();
    kReflectionProbeGroup *group = new kReflectionProbeGroup();
    group->setName("Reflection Probe Group");
    group->setScaleForced(kVec3(10.0f, 10.0f, 10.0f));
    group->setProbeSize(lightingSettings.reflectionProbeSpacing);
    s->addObject(group);
    kString uuid = group->getUuid();

    finishCreate(this, group, s, [this, s, group, uuid]()
                 {
        s->removeObject(group);
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == group) selectedObject = nullptr;
        if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, group, uuid]()
                 {
        s->addObject(group, uuid);
        selectedObject = group;
        selectObject(uuid, true);
        if (panelHierarchy) panelHierarchy->refreshList(); });
}

void Manager::createLightProbe()
{
    kScene *s = getCreationScene();
    if (!s)
        return;
    kLightProbe *probe = new kLightProbe();
    probe->setName("Light Probe");
    s->addObject(probe);
    kString uuid = probe->getUuid();
    finishCreate(this, probe, s, [this, s, probe, uuid]()
                 {
        s->removeObject(probe);
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == probe) selectedObject = nullptr;
        if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, probe, uuid]()
                 {
        s->addObject(probe, uuid);
        selectedObject = probe;
        selectObject(uuid, true);
        if (panelHierarchy) panelHierarchy->refreshList(); });
}

void Manager::createReflectionProbe()
{
    kScene *s = getCreationScene();
    if (!s)
        return;
    kReflectionProbe *probe = new kReflectionProbe();
    probe->setName("Reflection Probe");
    s->addObject(probe);
    kString uuid = probe->getUuid();
    finishCreate(this, probe, s, [this, s, probe, uuid]()
                 {
        s->removeObject(probe);
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == probe) selectedObject = nullptr;
        if (panelHierarchy) panelHierarchy->refreshList(); }, [this, s, probe, uuid]()
                 {
        s->addObject(probe, uuid);
        selectedObject = probe;
        selectObject(uuid, true);
        if (panelHierarchy) panelHierarchy->refreshList(); });
}

kLightProbeGroup *Manager::getSelectedLightProbeGroup()
{
    kObject *sel = getActiveSelectedObject();
    return dynamic_cast<kLightProbeGroup *>(sel);
}

kReflectionProbeGroup *Manager::getSelectedReflectionProbeGroup()
{
    kObject *sel = getActiveSelectedObject();
    return dynamic_cast<kReflectionProbeGroup *>(sel);
}

void Manager::addLightProbeToSelectedGroup()
{
    kLightProbeGroup *group = getSelectedLightProbeGroup();
    kScene *s = getCreationScene();
    if (!group || !s)
        return;

    int count = 0;
    for (kObject *child : group->getChildren())
        if (dynamic_cast<kLightProbe *>(child))
            ++count;

    // First probe at the group centre; later clicks fan out slightly so they
    // do not stack exactly.
    kVec3 local(0.0f);
    if (count > 0)
    {
        const int cx = count % 3;
        const int cz = (count / 3) % 3;
        local = kVec3((cx - 1) * 0.25f, 0.0f, (cz - 1) * 0.25f);
    }

    kLightProbe *probe = new kLightProbe();
    probe->setName("Light Probe " + std::to_string(count + 1));
    probe->setUuid(generateUuid());
    probe->setInfluenceRadius(group->getProbeSize());
    probe->setParent(group);
    probe->setPositionForced(local);
    lightingPushChildCommand(this, probe, s);

    projectSaved = false;
    refreshWindowTitle();
    if (panelHierarchy)
        panelHierarchy->refreshList();
}

void Manager::addReflectionProbeToSelectedGroup()
{
    kReflectionProbeGroup *group = getSelectedReflectionProbeGroup();
    kScene *s = getCreationScene();
    if (!group || !s)
        return;

    int count = 0;
    for (kObject *child : group->getChildren())
        if (dynamic_cast<kReflectionProbe *>(child))
            ++count;

    kVec3 local(0.0f);
    if (count > 0)
    {
        const int cx = count % 3;
        const int cz = (count / 3) % 3;
        local = kVec3((cx - 1) * 0.25f, 0.0f, (cz - 1) * 0.25f);
    }

    kReflectionProbe *probe = new kReflectionProbe();
    probe->setName("Reflection Probe " + std::to_string(count + 1));
    probe->setUuid(generateUuid());
    probe->setInfluenceRadius(group->getProbeSize());
    probe->setParent(group);
    probe->setPositionForced(local);
    lightingPushChildCommand(this, probe, s);

    projectSaved = false;
    refreshWindowTitle();
    if (panelHierarchy)
        panelHierarchy->refreshList();
}

namespace
{
    void lightingAutoAddProbes(Manager *mgr, kObject *group, bool reflection,
                               const LightingBakeSettings &settings)
    {
        if (!mgr || !group)
            return;
        kScene *s = mgr->getCreationScene();
        if (!s || s->getRootNode() == nullptr)
            return;
        if (!group->getActive())
            return;

        lightingRefreshTransforms(s->getRootNode());

        // The group's probe size drives placement density: smaller probes are
        // spaced tighter and therefore pack more probes into the same volume.
        // The global spacing setting is only a fallback when no size is set.
        float groupProbeSize = 0.0f;
        if (reflection)
        {
            if (kReflectionProbeGroup *rg = dynamic_cast<kReflectionProbeGroup *>(group))
                groupProbeSize = rg->getProbeSize();
        }
        else
        {
            if (kLightProbeGroup *lg = dynamic_cast<kLightProbeGroup *>(group))
                groupProbeSize = lg->getProbeSize();
        }
        const float fallbackSpacing = reflection ? settings.reflectionProbeSpacing
                                                 : settings.lightProbeSpacing;
        const float spacing = std::max(0.05f, groupProbeSize > 0.0f
                                                  ? groupProbeSize : fallbackSpacing);
        const kMat4 gm = group->getModelMatrixWorld();
        const float sx = glm::length(kVec3(gm[0][0], gm[0][1], gm[0][2]));
        const float sy = glm::length(kVec3(gm[1][0], gm[1][1], gm[1][2]));
        const float sz = glm::length(kVec3(gm[2][0], gm[2][1], gm[2][2]));
        if (sx < 1e-4f || sy < 1e-4f || sz < 1e-4f)
            return;

        // Grid cell size starts at the requested probe spacing. When a very
        // small spacing would create more cells than can be sampled, grow the
        // cell uniformly so the search stays bounded while still filling the
        // whole volume instead of a single corner.
        const int maxAxis = 64;
        const int maxCells = 32768;
        float cell = spacing;
        auto gridDim = [maxAxis](float extent, float step)
        {
            return std::max(1, std::min(maxAxis, (int)std::ceil(extent / step)));
        };
        int nx = gridDim(sx, cell);
        int ny = gridDim(sy, cell);
        int nz = gridDim(sz, cell);
        const double cellCount = (double)nx * (double)ny * (double)nz;
        if (cellCount > (double)maxCells)
        {
            cell *= (float)std::cbrt(cellCount / (double)maxCells);
            nx = gridDim(sx, cell);
            ny = gridDim(sy, cell);
            nz = gridDim(sz, cell);
        }
        while ((double)nx * ny * nz > (double)maxCells)
        {
            cell *= 1.25f;
            nx = gridDim(sx, cell);
            ny = gridDim(sy, cell);
            nz = gridDim(sz, cell);
        }

        kVec3 groupMin, groupMax;
        lightingGroupBoxWorld(group, groupMin, groupMax);
        // The near-geometry search radius must cover at least the actual grid
        // cell, otherwise a capped grid can step right over thin geometry and
        // find no probes at all.
        const float actualCell = std::max({sx / (float)nx, sy / (float)ny,
                                           sz / (float)nz});
        const float proximity = std::max(spacing * 0.75f, actualCell * 0.75f);

        std::vector<kMesh *> meshes;
        lightingCollectMeshes(s->getRootNode(), meshes);
        struct MeshBounds { kVec3 min; kVec3 max; bool large; };
        const float groupMaxExtent = std::max({
            groupMax.x - groupMin.x, groupMax.y - groupMin.y, groupMax.z - groupMin.z});
        const float largeThreshold = std::max(1.0f, groupMaxExtent * 4.0f);
        std::vector<MeshBounds> meshBounds;
        meshBounds.reserve(meshes.size());
        for (kMesh *mesh : meshes)
        {
            kVec3 aabbMin;
            kVec3 aabbMax;
            if (!lightingMeshWorldBounds(mesh, aabbMin, aabbMax))
                continue;
            if (aabbMax.x < groupMin.x - proximity || aabbMin.x > groupMax.x + proximity ||
                aabbMax.y < groupMin.y - proximity || aabbMin.y > groupMax.y + proximity ||
                aabbMax.z < groupMin.z - proximity || aabbMin.z > groupMax.z + proximity)
                continue;
            const float meshMaxExtent = std::max({
                aabbMax.x - aabbMin.x, aabbMax.y - aabbMin.y, aabbMax.z - aabbMin.z});
            meshBounds.push_back({aabbMin, aabbMax, meshMaxExtent > largeThreshold});
        }

        // Existing probes under this group (of the same kind) are avoided so
        // repeated Auto Add clicks extend the set instead of duplicating it.
        std::vector<kVec3> existingWorld;
        int existingCount = 0;
        for (kObject *child : group->getChildren())
        {
            const bool isProbe = reflection
                                     ? (dynamic_cast<kReflectionProbe *>(child) != nullptr)
                                     : (dynamic_cast<kLightProbe *>(child) != nullptr);
            if (!isProbe)
                continue;
            ++existingCount;
            existingWorld.push_back(child->getGlobalPosition());
        }
        // Smaller probe sizes may legitimately place many more probes.
        const int maxProbes = reflection ? 64 : 512;
        const int remaining = maxProbes - existingCount;
        if (remaining <= 0)
            return;

        const float minSpacing = spacing * 0.5f;
        std::vector<kVec3> candidates;
        for (int iy = 0; iy < ny; ++iy)
        {
            for (int iz = 0; iz < nz; ++iz)
            {
                for (int ix = 0; ix < nx; ++ix)
                {
                    const kVec3 local(-0.5f + ((float)ix + 0.5f) / (float)nx,
                                      -0.5f + ((float)iy + 0.5f) / (float)ny,
                                      -0.5f + ((float)iz + 0.5f) / (float)nz);
                    const kVec4 wp4 = gm * kVec4(local, 1.0f);
                    const kVec3 wp(wp4.x, wp4.y, wp4.z);

                    bool inside = false;
                    bool nearMesh = false;
                    for (const MeshBounds &mb : meshBounds)
                    {
                        if (!mb.large && lightingInsideAABB(wp, mb.min, mb.max))
                        {
                            inside = true;
                            break;
                        }
                        if (lightingDistancePointAABB(wp, mb.min, mb.max) <= proximity)
                            nearMesh = true;
                    }
                    if (inside || !nearMesh)
                        continue;

                    bool tooClose = false;
                    for (const kVec3 &p : existingWorld)
                    {
                        if (glm::length(p - wp) < minSpacing)
                        {
                            tooClose = true;
                            break;
                        }
                    }
                    if (tooClose)
                        continue;

                    candidates.push_back(local);
                }
            }
        }

        // Pick an evenly distributed subset of the valid grid cells so a dense
        // grid does not fill only the first corner up to the probe budget.
        int added = 0;
        const int target = std::min((int)candidates.size(), remaining);
        for (int i = 0; i < target; ++i)
        {
            const size_t idx = ((size_t)i * candidates.size()) / (size_t)target;
            const kVec3 local = candidates[idx];

            kObject *probe = reflection ? (kObject *)new kReflectionProbe()
                                        : (kObject *)new kLightProbe();
            if (kReflectionProbe *rp = dynamic_cast<kReflectionProbe *>(probe))
                rp->setInfluenceRadius(spacing);
            else if (kLightProbe *lp = dynamic_cast<kLightProbe *>(probe))
                lp->setInfluenceRadius(spacing);
            probe->setName((reflection ? "Reflection Probe " : "Light Probe ") +
                           std::to_string(existingCount + added + 1));
            probe->setUuid(generateUuid());
            probe->setParent(group);
            probe->setPositionForced(local);
            lightingPushChildCommand(mgr, probe, s);
            ++added;
        }

        if (added > 0)
        {
            mgr->projectSaved = false;
            mgr->refreshWindowTitle();
            if (mgr->panelHierarchy)
                mgr->panelHierarchy->refreshList();
        }
        if (mgr->panelConsole)
        {
            if (added > 0)
                mgr->panelConsole->addLog(LogLevel::Info,
                    "[Lighting] Auto-added %d %s probe(s) to '%s'.",
                    added, reflection ? "reflection" : "light", group->getName().c_str());
            else
                mgr->panelConsole->addLog(LogLevel::Warning,
                    "[Lighting] No probe positions found near meshes inside '%s'. "
                    "Scale the group box over geometry or increase the probe size.",
                    group->getName().c_str());
        }
    }
}

void Manager::autoAddLightProbesToSelectedGroup()
{
    kLightProbeGroup *group = getSelectedLightProbeGroup();
    if (!group)
        return;
    ensureLightingSettingsLoaded();
    lightingAutoAddProbes(this, group, false, lightingSettings);
}

void Manager::autoAddReflectionProbesToSelectedGroup()
{
    kReflectionProbeGroup *group = getSelectedReflectionProbeGroup();
    if (!group)
        return;
    ensureLightingSettingsLoaded();
    lightingAutoAddProbes(this, group, true, lightingSettings);
}

void Manager::clearLightProbesInSelectedGroup()
{
    kLightProbeGroup *group = getSelectedLightProbeGroup();
    if (!group)
        return;
    if (lightingBakeActive)
        cancelLightingBakeAndWait();

    std::set<kString> removedUuids;
    const std::vector<kObject *> children = group->getChildren();
    for (kObject *child : children)
    {
        kLightProbe *probe = dynamic_cast<kLightProbe *>(child);
        if (!probe)
            continue;
        const kString uuid = probe->getUuid();
        removedUuids.insert(uuid);
        probe->detachFromParent();
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == probe)
            selectedObject = nullptr;
        deleteObjectRecursive(probe);
    }
    if (removedUuids.empty())
        return;

    if (projectOpened && !projectPath.empty())
    {
        if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
            loadLightingCache();
        lightingLightProbeCache.erase(
            std::remove_if(lightingLightProbeCache.begin(), lightingLightProbeCache.end(),
                           [&removedUuids](const LightingLightProbeCacheEntry &e)
                           { return removedUuids.count(e.uuid) > 0; }),
            lightingLightProbeCache.end());
        saveLightingCache();
        refreshLightingCacheInfo();
    }

    lightingStatus = "Cleared " + std::to_string(removedUuids.size()) +
                     " light probe(s) from '" + group->getName() + "'.";
    if (panelHierarchy)
        panelHierarchy->refreshList();
    projectSaved = false;
    refreshWindowTitle();
    if (panelConsole)
        panelConsole->addLog(LogLevel::Info,
                             "[Lighting] Cleared %d light probe(s) from '%s'.",
                             (int)removedUuids.size(), group->getName().c_str());
}

void Manager::clearReflectionProbesInSelectedGroup()
{
    kReflectionProbeGroup *group = getSelectedReflectionProbeGroup();
    if (!group)
        return;
    if (lightingBakeActive)
        cancelLightingBakeAndWait();

    std::set<kString> removedUuids;
    const std::vector<kObject *> children = group->getChildren();
    for (kObject *child : children)
    {
        kReflectionProbe *probe = dynamic_cast<kReflectionProbe *>(child);
        if (!probe)
            continue;
        const kString uuid = probe->getUuid();
        removedUuids.insert(uuid);
        probe->detachFromParent();
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == probe)
            selectedObject = nullptr;
        deleteObjectRecursive(probe);
    }
    if (removedUuids.empty())
        return;

    if (projectOpened && !projectPath.empty())
    {
        if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
            loadLightingCache();
        std::vector<kString> fileBases;
        for (const LightingReflectionProbeCacheEntry &e : lightingReflectionProbeCache)
        {
            if (removedUuids.count(e.uuid) > 0 && !e.fileBase.empty())
                fileBases.push_back(e.fileBase);
        }
        lightingReflectionProbeCache.erase(
            std::remove_if(lightingReflectionProbeCache.begin(),
                           lightingReflectionProbeCache.end(),
                           [&removedUuids](const LightingReflectionProbeCacheEntry &e)
                           { return removedUuids.count(e.uuid) > 0; }),
            lightingReflectionProbeCache.end());
        static const char *faceSuffixes[] = {"_px.png", "_nx.png", "_py.png",
                                             "_ny.png", "_pz.png", "_nz.png"};
        std::error_code ec;
        for (const kString &fileBase : fileBases)
        {
            const fs::path base = projectPath / fileBase;
            for (const char *suffix : faceSuffixes)
                fs::remove(base.string() + suffix, ec);
        }
        saveLightingCache();
        refreshLightingCacheInfo();
    }

    lightingStatus = "Cleared " + std::to_string(removedUuids.size()) +
                     " reflection probe(s) from '" + group->getName() + "'.";
    if (panelHierarchy)
        panelHierarchy->refreshList();
    projectSaved = false;
    refreshWindowTitle();
    if (panelConsole)
        panelConsole->addLog(LogLevel::Info,
                             "[Lighting] Cleared %d reflection probe(s) from '%s'.",
                             (int)removedUuids.size(), group->getName().c_str());
}

void Manager::generateLighting(bool blocking)
{
    auto logWarning = [this](const std::string &message)
    {
        if (panelConsole)
            panelConsole->addLog(LogLevel::Warning, "[Lighting] %s", message.c_str());
    };

    if (!projectOpened || projectPath.empty())
    {
        logWarning("Open a project and a world before generating lighting.");
        return;
    }
    if (worldLoading)
    {
        logWarning("Wait for the world to finish loading before generating lighting.");
        return;
    }
    if (hierarchyShowsPrefab)
    {
        logWarning("Exit prefab editing before generating lighting.");
        return;
    }
    if (scene == nullptr)
    {
        logWarning("No active scene to bake.");
        return;
    }
    if (lightingBakeActive)
    {
        logWarning("A lighting bake is already running.");
        return;
    }

    ensureLightingSettingsLoaded();
    if (!lightingSettings.bakeLightmaps && !lightingSettings.bakeLightProbes &&
        !lightingSettings.bakeReflectionProbes)
    {
        logWarning("All bake stages are disabled in the Lighting panel.");
        return;
    }

    if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
        loadLightingCache();

    kAssetManager *am = getAssetManager();
    if (am == nullptr)
    {
        logWarning("Asset manager is unavailable.");
        return;
    }

    saveLightingSettings();
    const fs::path lightingRoot = projectPath / "Library" / "Lighting";
    std::error_code ec;

    // Collect the scene pieces once. The bake itself uses the same stable keys
    // assigned here so imported sub-meshes can find their lightmaps after a
    // world reload even though their UUIDs are regenerated.
    std::vector<kMesh *> allMeshes;
    lightingCollectMeshesAll(scene->getRootNode(), allMeshes);
    std::vector<kLightProbe *> lightProbes;
    std::vector<kReflectionProbe *> reflectionProbes;
    lightingCollectProbes(scene->getRootNode(), lightProbes, reflectionProbes);

    if (lightingSettings.bakeLightmaps)
    {
        for (kMesh *mesh : allMeshes)
            mesh->clearLightmap();
        fs::remove_all(lightingRoot / "Lightmaps", ec);
        lightingLightmapCache.clear();
    }
    if (lightingSettings.bakeLightProbes)
    {
        for (kLightProbe *probe : lightProbes)
            probe->clearBakedData();
        lightingLightProbeCache.clear();
    }
    if (lightingSettings.bakeReflectionProbes)
    {
        for (kReflectionProbe *probe : reflectionProbes)
            probe->clearBakedData();
        fs::remove_all(lightingRoot / "Probes", ec);
        lightingReflectionProbeCache.clear();
    }

    const auto startTime = std::chrono::steady_clock::now();

    // Capture a self-contained snapshot on the main thread so the heavy ray
    // tracing can run on a worker without touching live scene objects.
    auto albedoResolver = [this](kMaterial *mat) { return resolveMaterialAlbedo(mat); };
    auto emissiveResolver = [this](kMaterial *mat) { return resolveMaterialEmissive(mat); };
    std::unique_ptr<LightingBakeJob> job = prepareLightingBakeJob(scene, projectPath,
                                                                  lightingSettings,
                                                                  albedoResolver, emissiveResolver);
    if (!job)
    {
        lightingStatus = "Lighting bake failed.";
        logWarning("Lighting bake failed.");
        return;
    }

    if (blocking)
    {
        LightingBakeResult result = runLightingBakeJob(*job, nullptr, nullptr);
        if (result.success)
            applyLightingBakeResult(*job, result);
        finishLightingBake(result, startTime);
        return;
    }

    lightingBakeJob = std::move(job);
    lightingBakeWorkerResult = LightingBakeResult{};
    {
        std::lock_guard<std::mutex> lock(lightingBakeMutex);
        lightingBakeSharedProgress = 0.0f;
        lightingBakeSharedStatus = "Preparing lighting bake...";
    }
    lightingBakeDisplayProgress = 0.0f;
    lightingBakeDisplayStatus = "Preparing lighting bake...";
    lightingBakeStartTime = startTime;
    lightingBakeCancel.store(false);
    lightingBakeDone.store(false);
    lightingBakeActive = true;
    lightingBakePopupOpened = false;
    lightingStatus = "Baking lighting...";

    if (lightingBakeThread.joinable())
        lightingBakeThread.join();
    lightingBakeThread = std::thread([this]()
    {
        auto progressFn = [this](float fraction, const std::string &status)
        {
            std::lock_guard<std::mutex> lock(lightingBakeMutex);
            lightingBakeSharedProgress = fraction;
            lightingBakeSharedStatus = status;
        };
        LightingBakeResult result = runLightingBakeJob(*lightingBakeJob, progressFn,
                                                       &lightingBakeCancel);
        {
            std::lock_guard<std::mutex> lock(lightingBakeMutex);
            lightingBakeWorkerResult = std::move(result);
        }
        lightingBakeDone.store(true);
    });
}

void Manager::updateLightingBake()
{
    if (!lightingBakeActive)
        return;

    {
        std::lock_guard<std::mutex> lock(lightingBakeMutex);
        lightingBakeDisplayProgress = lightingBakeSharedProgress;
        lightingBakeDisplayStatus = lightingBakeSharedStatus;
    }
    if (lightingBakeCancel.load())
        lightingBakeDisplayStatus = "Cancelling...";

    if (!lightingBakeDone.load())
        return;

    if (lightingBakeThread.joinable())
        lightingBakeThread.join();

    LightingBakeResult result;
    {
        std::lock_guard<std::mutex> lock(lightingBakeMutex);
        result = std::move(lightingBakeWorkerResult);
        lightingBakeWorkerResult = LightingBakeResult{};
        lightingBakeDisplayProgress = lightingBakeSharedProgress;
        lightingBakeDisplayStatus = lightingBakeSharedStatus;
    }

    const bool wasCancelled = lightingBakeCancel.load();
    lightingBakeActive = false;
    lightingBakeDisplayProgress = 1.0f;

    if (result.success && !wasCancelled && lightingBakeJob)
        applyLightingBakeResult(*lightingBakeJob, result);
    lightingBakeJob.reset();

    if (!result.success || wasCancelled)
    {
        if (panelConsole)
        {
            if (wasCancelled)
                panelConsole->addLog(LogLevel::Warning, "[Lighting] Lighting bake cancelled.");
            else
                panelConsole->addLog(LogLevel::Warning, "[Lighting] Lighting bake failed.");
            for (const std::string &warning : result.warnings)
                panelConsole->addLog(LogLevel::Warning, "[Lighting] %s", warning.c_str());
        }
        lightingStatus = wasCancelled ? "Lighting bake cancelled." : "Lighting bake failed.";
        return;
    }

    finishLightingBake(result, lightingBakeStartTime);
}

void Manager::cancelLightingBake()
{
    if (!lightingBakeActive)
        return;
    lightingBakeCancel.store(true);
    {
        std::lock_guard<std::mutex> lock(lightingBakeMutex);
        lightingBakeSharedStatus = "Cancelling...";
    }
    lightingBakeDisplayStatus = "Cancelling...";
}

void Manager::cancelLightingBakeAndWait()
{
    if (!lightingBakeActive)
        return;
    lightingBakeCancel.store(true);
    if (lightingBakeThread.joinable())
        lightingBakeThread.join();
    lightingBakeActive = false;
    lightingBakeJob.reset();
    {
        std::lock_guard<std::mutex> lock(lightingBakeMutex);
        lightingBakeWorkerResult = LightingBakeResult{};
        lightingBakeSharedProgress = 0.0f;
        lightingBakeSharedStatus.clear();
    }
    lightingBakeCancel.store(false);
    lightingBakeDone.store(false);
    lightingBakePopupOpened = false;
}

void Manager::drawLightingBakeOverlay()
{
    if (lightingBakeActive && !lightingBakePopupOpened)
    {
        ImGui::OpenPopup("Baking Lighting##kemena_lightbake");
        lightingBakePopupOpened = true;
    }
    if (!lightingBakePopupOpened)
        return;

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_Appearing);

    if (ImGui::BeginPopupModal("Baking Lighting##kemena_lightbake", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        if (lightingBakeActive)
        {
            const char *status = lightingBakeDisplayStatus.empty()
                                     ? "Baking lighting..."
                                     : lightingBakeDisplayStatus.c_str();
            ImGui::TextUnformatted(status);

            float p = lightingBakeDisplayProgress;
            if (p < 0.0f) p = 0.0f;
            if (p > 1.0f) p = 1.0f;
            ImGui::ProgressBar(p, ImVec2(420.0f, 0.0f));

            const double elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - lightingBakeStartTime).count();
            ImGui::Spacing();
            ImGui::TextDisabled("Elapsed %.1fs", elapsed);

            ImGui::Spacing();
            if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)))
                cancelLightingBake();
        }
        else
        {
            ImGui::CloseCurrentPopup();
            lightingBakePopupOpened = false;
        }
        ImGui::EndPopup();
    }
    else
    {
        lightingBakePopupOpened = false;
    }
}

void Manager::finishLightingBake(LightingBakeResult &result,
                                 std::chrono::steady_clock::time_point startTime)
{
    auto logInfo = [this](const char *message)
    {
        if (panelConsole)
            panelConsole->addLog(LogLevel::Info, "[Lighting] %s", message);
    };
    auto logWarning = [this](const std::string &message)
    {
        if (panelConsole)
            panelConsole->addLog(LogLevel::Warning, "[Lighting] %s", message.c_str());
    };

    for (const std::string &warning : result.warnings)
        logWarning(warning);

    if (!result.success)
    {
        lightingStatus = "Lighting bake failed.";
        logWarning("Lighting bake failed.");
        return;
    }

    kAssetManager *am = getAssetManager();
    if (am == nullptr)
    {
        lightingStatus = "Lighting bake failed.";
        logWarning("Asset manager is unavailable.");
        return;
    }

    // Load newly-baked lightmap textures and fill the cache manifest.
    for (const BakedLightmapInfo &info : result.lightmaps)
    {
        if (info.mesh == nullptr)
            continue;
        const fs::path imagePath = projectPath / info.relativeFile;
        if (fs::exists(imagePath))
        {
            kTexture2D *tex = am->loadTexture2D(imagePath.string(), "lightmap",
                                                kTextureFormat::TEX_FORMAT_SRGBA);
            if (tex)
                info.mesh->setLightmapTexture(tex);
            else
                logWarning("Could not load baked lightmap '" + imagePath.string() + "'.");
        }
        LightingLightmapCacheEntry entry;
        entry.key = info.key;
        entry.file = info.relativeFile;
        entry.width = info.width;
        entry.height = info.height;
        entry.scale = info.scale;
        entry.uvScale = info.uvScale;
        entry.uvOffset = info.uvOffset;
        entry.usePrimaryUV = info.usePrimaryUV;
        entry.meshUuid = info.mesh->getUuid();
        entry.meshName = info.mesh->getName();
        lightingLightmapCache.push_back(std::move(entry));
    }

    if (lightingSettings.bakeLightProbes)
    {
        for (const BakedLightProbeInfo &info : result.lightProbes)
        {
            if (info.probe == nullptr)
                continue;
            LightingLightProbeCacheEntry entry;
            entry.uuid = info.probe->getUuid();
            entry.name = info.probe->getName();
            entry.irradiance = info.irradiance;
            lightingLightProbeCache.push_back(std::move(entry));
        }
    }

    if (lightingSettings.bakeReflectionProbes)
    {
        // Reflection probes are captured by rendering six 90-degree camera
        // views per probe into the cube-face PNGs (no ray tracing). This runs
        // here on the main thread after the baked lightmap textures have been
        // loaded so the captured views match the lit scene.
        result.reflectionProbes.clear();
        std::vector<kLightProbe *> ignoredLightProbes;
        std::vector<kReflectionProbe *> reflections;
        if (scene != nullptr && scene->getRootNode() != nullptr)
            lightingCollectProbes(scene->getRootNode(), ignoredLightProbes, reflections);
        const int probeResolution =
            std::clamp(lightingSettings.reflectionProbeResolution, 32, 4096);
        for (size_t i = 0; i < reflections.size(); ++i)
        {
            kReflectionProbe *probe = reflections[i];
            if (probe == nullptr)
                continue;
            probe->calculateModelMatrix();
            const kString base = "Library/Lighting/Probes/" +
                                 (probe->getUuid().empty()
                                      ? ("probe_" + std::to_string(i))
                                      : probe->getUuid());
            bool staticMeshesOnly = true;
            if (kReflectionProbeGroup *group = lightingReflectionProbeGroupFor(probe))
                staticMeshesOnly = group->getStaticMeshOnly();
            std::vector<std::string> warnings;
            const bool captured =
                renderCubemapFaces(world, scene, probe->getGlobalPosition(), probeResolution,
                                   base, projectPath, nullptr, &warnings, staticMeshesOnly);
            for (const std::string &warning : warnings)
                logWarning(warning);
            if (!captured)
            {
                probe->clearBakedData();
                logWarning("Reflection probe capture failed for '" + base + "'.");
                continue;
            }
            result.reflectionProbes.push_back({probe, base, probeResolution});
        }
    }

    if (lightingSettings.bakeReflectionProbes)
    {
        for (const BakedReflectionProbeInfo &info : result.reflectionProbes)
        {
            if (info.probe == nullptr)
                continue;
            const fs::path base = projectPath / info.relativeBase;
            kTextureCube *cube = am->loadTextureCube(
                base.string() + "_px.png", base.string() + "_nx.png",
                base.string() + "_py.png", base.string() + "_ny.png",
                base.string() + "_pz.png", base.string() + "_nz.png",
                "reflection_probe");
            if (!cube)
            {
                info.probe->clearBakedData();
                logWarning("Could not load baked reflection probe '" +
                           info.relativeBase + "'.");
                continue;
            }
            info.probe->setBakedCubemap(cube, info.relativeBase);

            LightingReflectionProbeCacheEntry entry;
            entry.uuid = info.probe->getUuid();
            entry.name = info.probe->getName();
            entry.fileBase = info.relativeBase;
            entry.resolution = info.resolution;
            lightingReflectionProbeCache.push_back(std::move(entry));
        }
    }

    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - startTime).count();
    lightingLastBake = lightingTimestamp();
    lightingStatus = "Baked " + std::to_string(result.lightmaps.size()) +
                     " lightmap(s), " + std::to_string(result.lightProbes.size()) +
                     " light probe(s), " + std::to_string(result.reflectionProbes.size()) +
                     " reflection probe(s) in " + std::to_string(elapsed).substr(0, 5) + "s.";
    if (!result.warnings.empty())
        lightingStatus += " " + std::to_string(result.warnings.size()) + " warning(s).";
    if (result.skippedMeshes > 0)
        lightingStatus += " " + std::to_string(result.skippedMeshes) + " mesh(es) skipped.";

    saveLightingCache();
    refreshLightingCacheInfo();
    projectSaved = false;
    refreshWindowTitle();
    logInfo(lightingStatus.c_str());
}

void Manager::clearLightmaps()
{
    if (!projectOpened || projectPath.empty())
        return;
    if (!scene)
        return;
    if (lightingBakeActive)
        cancelLightingBakeAndWait();

    if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
        loadLightingCache();

    std::vector<kMesh *> meshes;
    lightingCollectMeshesAll(scene->getRootNode(), meshes);
    for (kMesh *mesh : meshes)
        mesh->clearLightmap();

    std::error_code ec;
    fs::remove_all(projectPath / "Library" / "Lighting" / "Lightmaps", ec);
    lightingLightmapCache.clear();
    lightingLastBake.clear();
    lightingStatus = "Cleared all lightmaps.";
    saveLightingCache();
    refreshLightingCacheInfo();
    projectSaved = false;
    refreshWindowTitle();
    if (panelConsole)
        panelConsole->addLog(LogLevel::Info, "[Lighting] Cleared all lightmaps.");
}

void Manager::clearLightProbes()
{
    if (!projectOpened || projectPath.empty() || !scene)
        return;
    if (lightingBakeActive)
        cancelLightingBakeAndWait();

    if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
        loadLightingCache();

    std::vector<kLightProbe *> lightProbes;
    std::vector<kReflectionProbe *> reflectionProbes;
    lightingCollectProbes(scene->getRootNode(), lightProbes, reflectionProbes);

    for (kLightProbe *probe : lightProbes)
    {
        if (!probe)
            continue;
        kObject *parent = probe->getParent();
        const kString uuid = probe->getUuid();
        if (parent == scene->getRootNode())
            scene->removeObject(probe);
        else if (parent)
            probe->detachFromParent();
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == probe)
            selectedObject = nullptr;
        deleteObjectRecursive(probe);
    }

    lightingLightProbeCache.clear();
    lightingStatus = "Cleared all light probes.";
    saveLightingCache();
    refreshLightingCacheInfo();
    if (panelHierarchy)
        panelHierarchy->refreshList();
    projectSaved = false;
    refreshWindowTitle();
    if (panelConsole)
        panelConsole->addLog(LogLevel::Info, "[Lighting] Cleared all light probes.");
}

void Manager::clearReflectionProbes()
{
    if (!projectOpened || projectPath.empty() || !scene)
        return;
    if (lightingBakeActive)
        cancelLightingBakeAndWait();

    if (!lightingCacheLoaded || lightingCacheProject != projectPath.string())
        loadLightingCache();

    std::vector<kLightProbe *> lightProbes;
    std::vector<kReflectionProbe *> reflectionProbes;
    lightingCollectProbes(scene->getRootNode(), lightProbes, reflectionProbes);

    for (kReflectionProbe *probe : reflectionProbes)
    {
        if (!probe)
            continue;
        kObject *parent = probe->getParent();
        const kString uuid = probe->getUuid();
        if (parent == scene->getRootNode())
            scene->removeObject(probe);
        else if (parent)
            probe->detachFromParent();
        selectedObjects.erase(std::remove(selectedObjects.begin(), selectedObjects.end(), uuid),
                              selectedObjects.end());
        if (selectedObject == probe)
            selectedObject = nullptr;
        deleteObjectRecursive(probe);
    }

    std::error_code ec;
    fs::remove_all(projectPath / "Library" / "Lighting" / "Probes", ec);
    lightingReflectionProbeCache.clear();
    lightingStatus = "Cleared all reflection probes.";
    saveLightingCache();
    refreshLightingCacheInfo();
    if (panelHierarchy)
        panelHierarchy->refreshList();
    projectSaved = false;
    refreshWindowTitle();
    if (panelConsole)
        panelConsole->addLog(LogLevel::Info, "[Lighting] Cleared all reflection probes.");
}
