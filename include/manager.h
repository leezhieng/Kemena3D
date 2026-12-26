#ifndef FILEMANAGER_H
#define FILEMANAGER_H

#include <string>
#include <vector>
#include <map>
#include <set>
#include <array>
#include <random>
#include <iostream>
#include <filesystem>
#include <fstream>

#include <sstream>
#include <iomanip>
#include <memory>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>

#include <kemena/kwindow.h>
#include <kemena/kworld.h>
#include <kemena/krenderer.h>
#include <kemena/kscene.h>
#include <kemena/kmeshgenerator.h>
#include <kemena/klight.h>
#include <kemena/kcamera.h>
#include <kemena/kdecal.h>
#include <kemena/kassetmanager.h>
#include <kemena/koffscreenrenderer.h>
#include <kemena/kprefab.h>
#include <kemena/kterrain.h>
#include <kemena/kpackage.h>
#include <kemena/kanimator.h>
#include <kemena/kanimationmask.h>
#include <kemena/kskelanimation.h>

#include "commands.h"
#include <portable-file-dialogs.h>
#include <kemena/kguimanager.h>
#include <ImGuizmo.h>

#include "panel_project.h"
#include "panel_hierarchy.h"
#include "panel_console.h"
#include "panel_game.h"
#include "terrain.h"
#include "panel_animator.h"
#include "panel_animation.h"
#include "panel_particle.h"
#include "panel_gui.h"
#include "gui_animation.h"
#include <kemena/lighting_baker.h>

#ifdef _WIN32
#include <windows.h>
#elif __APPLE__
#include <mach-o/dyld.h>
#elif __linux__
#include <unistd.h>
#include <limits.h>
#endif

using namespace kemena;
namespace fs = std::filesystem;
using json = nlohmann::json;

/**
 * @brief Live shader-preview state shared between PanelShaderGraph and PanelInspector.
 *
 * Holds the most recently compiled shader so the inspector can show a preview
 * that tracks edits made in the shader editor.
 */
struct ShaderPreviewState
{
    bool active = false;
    std::string uuid;
    std::string glslSource;
    std::string shaderType;
    std::string shaderName;
};

/**
 * @brief Describes a single project asset file tracked by the project panel.
 */
struct FileInfo
{
    kString path;
    kString checksum;
    kString type;
};

/**
 * @brief A queued asset conversion/import job (mesh or image).
 */
struct ImportTask
{
    fs::path inputPath;
    fs::path outputPath;
    kString type;
    kString uuid;
    fs::path thumbnailPath;
    bool success = false;
    bool reported = false;
    kString errorMsg;
    std::vector<std::string> warnings;
    bool warningsLogged = false;

    /// Snapshot of the asset's import settings taken when the task was queued.
    ///
    /// Carried on the task instead of being re-read from Library/Metadata on the
    /// worker thread: Library/ is a regenerable (usually gitignored) cache, so a
    /// project moved between machines through git would otherwise re-import with
    /// default settings and silently reset the user's FBX scale, tangents, etc.
    json settings = json::object();

    /// Set once drawImportPopup has considered this finished task for a live
    /// world/scene refresh. The completion loop re-runs every frame while the
    /// popup is shown, so this keeps the relatedness scan and the reload to a
    /// single attempt per task.
    bool reloadHandled = false;
};

/**
 * @brief A queued thumbnail render, processed on the main thread after batch import.
 */
struct ThumbnailTask
{
    kString uuid;
    fs::path srcPath;
    fs::path thumbnailPath;
    kString type;
};

/**
 * @brief Lightweight reference to a scene object, used by the hierarchy panel.
 */
struct ObjectInfo
{
    kObject *object;
};

// --- Baked lighting cache (mirrors Library/Lighting/cache.json) -------------

struct LightingLightmapCacheEntry
{
    kString key;             ///< Stable root-instance + hierarchy-path key.
    kString file;            ///< Project-relative lightmap PNG path.
    int     width = 0;
    int     height = 0;
    float   scale = 1.0f;
    kVec2   uvScale = kVec2(1.0f);
    kVec2   uvOffset = kVec2(0.0f);
    bool    usePrimaryUV = false;
    kString meshUuid;
    kString meshName;
};

struct LightingLightProbeCacheEntry
{
    kString uuid;
    kString name;
    kVec3   irradiance = kVec3(0.0f);
};

struct LightingReflectionProbeCacheEntry
{
    kString uuid;
    kString name;
    kString fileBase;
    int     resolution = 0;
};

// Defined in panel_animator.h. Kept incomplete here so manager.h can be
// included from panel_animator.h without exposing the mutual-include cycle.
struct AnimatorGraph;

// Defined in panel_gui.h. Kept incomplete here for the same reason: manager.h
// is included *from* panel_gui.h (before GuiLayout is defined), so the UI
// layout cache can only refer to it through the forward declaration.
struct GuiLayout;
struct GuiWidget;

/**
 * @brief A named bone-mask group authored on a mesh asset.
 *
 * The mesh Inspector lets a user pick a bone range (start bone → end bone) and
 * save it under a custom name (e.g. "LowerArm"). The resolved, explicit @ref
 * bones list is what the runtime turns into a kAnimationMask; states then scale
 * their influence on the group by name.
 */
struct BoneMaskGroup
{
    std::string              name;  ///< User-facing group name (unique per mesh).
    std::vector<std::string> bones; ///< Resolved bone names covered by the group.
};

/**
 * @brief Runtime instance of an .animator controller attached to a scene object.
 *
 * Created by Manager::startAnimators() when the Game panel enters Play mode and
 * torn down again by Manager::stopAnimators() on Stop. The engine's kAnimator is
 * driven manually by Manager::stepAnimators() so the graph's state machine
 * (speed, loop, exit-time transitions and conditions) is honoured regardless of
 * which renderer draws the scene.
 */
struct RuntimeAnimator
{
    kString objectUuid;                                            ///< Object this controller drives.
    std::shared_ptr<AnimatorGraph> graph;                          ///< Parsed .animator controller (owned).
    kMesh *rootMesh = nullptr;                                     ///< Topmost mesh of the object subtree (non-owned).
    kAnimator *animator = nullptr;                                 ///< Engine skeletal animator (owned).
    std::vector<kSkeletalAnimation *> ownedClips;                  ///< Loaded clips (owned).
    std::unordered_map<std::string, kSkeletalAnimation *> clipForState; ///< animationUuid → clip.
    std::unordered_map<std::string, std::pair<float, float>> clipFrames; ///< animationUuid → (startFrame, endFrame).
    std::unordered_map<std::string, std::array<bool, 3>> clipRootMotion; ///< animationUuid → {rotation, positionY, positionXZ}.
    int currentStateId = -1;                                       ///< State currently playing.
    float stateTimeSeconds = 0.0f;                                 ///< Seconds since entering the current state.
    float blendStateTime = 0.0f;                                   ///< Seconds spent in the active blend tree (per-motion clip time).
    int blendSmoothStateId = -1;                                   ///< Blend tree whose Cross Fade weights are being eased (-1 = none).
    std::unordered_map<std::string, float> blendSmoothWeights;     ///< animationUuid -> eased blend weight for the active blend tree.
    std::unordered_map<std::string, float> variables;              ///< Controller variable values.

    // Bone-mask groups authored on the driven mesh (partial-animation regions).
    // Empty when the mesh defines none, in which case states ignore mask weights.
    std::vector<std::unique_ptr<kAnimationMask>> maskGroups;       ///< One mask per authored group (owned).
    std::unordered_map<std::string, size_t> maskGroupIndex;        ///< Group name → index into maskGroups.
    std::unique_ptr<kAnimationMask> restOfBodyMask;                ///< Bones not covered by any group (owned).
    bool hasMaskGroups = false;                                    ///< True when at least one group was built.
};

class PanelProject;
class PanelHierarchy;
class PanelConsole;
class PanelLogicGraph;
class PanelShaderGraph;
class PanelGame;
class PanelTerrain;
class PanelAnimator;
class PanelAnimation;
class PanelParticle;
class PanelGui;
class PanelLighting;

/**
 * @brief Central editor controller for a Kemena3D project.
 *
 * Owns and coordinates the editor's project, world, scene and selection state.
 * Acts as the hub for project lifecycle (new/open/save), asset management and
 * import, object creation and editing, prefab authoring, material assignment,
 * navigation-mesh baking, physics simulation, scripting, and game export. The
 * UI panels delegate their actions here.
 */
class Manager
{
public:
    Manager(kWindow *setWindow, kWorld *setWorld, kRenderer *setRenderer);
    virtual ~Manager();

    void setScene(kScene *s) { scene = s; }
    kScene *getScene() { return scene; }
    kRenderer *getRenderer() { return renderer; }
    void setGui(kGuiManager *g) { gui = g; }

    /**
     * @brief Sets the node gizmo icon billboard size and pushes it to all
     *        renderers (editor, game, prefab).
     * @param size Icon half-extent in world units.
     */
    void setIconGizmoSize(float size);
    /** @brief Returns the current node gizmo icon billboard size. */
    float getIconGizmoSize() const { return iconGizmoSize; }
    /** @brief Sets the visual radius of probe preview spheres. */
    void setProbeGizmoSize(float size);
    /** @brief Returns the visual radius of probe preview spheres. */
    float getProbeGizmoSize() const { return probeGizmoSize; }
    kObject *findObjectByUuid(const kString &uuid);
    void deleteSelectedObjects();
    void duplicateSelectedObjects();
    std::vector<TransformState> captureSelectedTransforms();

    /**
     * @brief Marks the static geometry octree of every active renderer dirty.
     *
     * The world, game, particle-preview and prefab renderers each keep their
     * own octree. Any scene mutation that adds, removes, reparents or transforms
     * a mesh must invalidate all of them — otherwise a newly added static mesh
     * is missing from the cached visibility set and is culled (the object
     * "disappears") until some unrelated action happens to rebuild the octree.
     */
    void dirtySceneOctrees();

    // --- Accessors ----------------------------------------------------------
    kWindow *getWindow() { return window; }
    kWorld *getWorld() { return world; }
    kAssetManager *getAssetManager() { return world ? world->getAssetManager() : nullptr; }

    /** @brief Returns the world renderer the editor drives. */
    kRenderer *getRenderer() const { return renderer; }

    /** @brief Returns the shared screen-space post shader, loading it on first use. */
    kShader *getScreenPostShader();
    /** @brief Returns the unlit textured-quad shader used by 3D GUI panels. */
    kShader *getWorldUiShader();

    /** @brief Persists the screen-space post settings for the current project. */
    void saveScreenEffectsSettings(const kRenderer::kScreenPostSettings &settings);

    /** @brief Loads persisted screen-space post settings; false when none exist. */
    bool loadScreenEffectsSettings(kRenderer::kScreenPostSettings &settings);
    kWorld *getActiveWorld() { return (activeMode == EditorMode::GameWorld) ? world : previewWorld; }
    kScene *getActiveScene() { return (activeMode == EditorMode::GameWorld) ? scene : (previewWorld ? previewWorld->getScenes().empty() ? nullptr : previewWorld->getScenes()[0] : nullptr); }

    /**
     * @brief Returns the world whose scene graph should be displayed in the hierarchy panel.
     *
     * When editing a prefab the hierarchy shows the prefab's isolated world;
     * otherwise it shows the game world.
     */
    kWorld *getHierarchyWorld() { return hierarchyShowsPrefab ? prefabWorld : world; }

    /**
     * @brief Returns the primary scene whose objects should be displayed in the hierarchy panel.
     *
     * When editing a prefab this is the prefab scene; otherwise the active game scene.
     * Editor overlay scenes (grid, etc.) are excluded.
     */
    kScene *getHierarchyScene() { return hierarchyShowsPrefab ? prefabScene : scene; }

    /**
     * @brief Returns the world where new objects should be created.
     *
     * When editing a prefab, new objects are added to the prefab's isolated
     * world; otherwise they go to the game world.
     */
    kWorld *getCreationWorld() { return hierarchyShowsPrefab ? prefabWorld : world; }

    /**
     * @brief Returns the scene where new objects should be created.
     *
     * When editing a prefab, new objects are added to the prefab scene;
     * otherwise they go to the active game scene.
     */
    kScene *getCreationScene() { return hierarchyShowsPrefab ? prefabScene : scene; }

    /**
     * @brief World-space point where newly created objects are placed.
     *
     * This is the editor camera's look-at / orbit point, so new objects appear
     * where the user is looking. After the user focuses an object with F it is
     * the framed object's centre; in prefab editing it is the prefab preview
     * camera's orbit pivot.
     */
    kVec3 getCreationPosition() const;

    // --- Edit actions -------------------------------------------------------
    void selectAll();
    void deselectAll();
    void invertSelection();

    // --- Object creation ----------------------------------------------------
    void createSceneObject();
    void createEmpty();
    void createMeshPrimitive(kMesh *mesh, const kString &name);

    /**
     * @brief Sets the editor gizmo shape on an object and keeps its icon
     *        material in sync (IMAGE gizmos get a billboard icon material,
     *        other shapes drop it).
     */
    void setObjectGizmoShape(kObject *obj, kGizmoShape shape);
    void createMeshFromFile();
    void createLight(kLightType type);
    void createCamera();
    void createTerrain();
    void createNavMesh();
    void createAudio();
    void createAudioListener();
    void createParticle();
    void createDecal();

    /**
     * @brief Creates a scene object that displays an Ingame UI (.ui) layout.
     *
     * Mirrors dropping a .ui asset from the Project panel into the scene: the
     * new object is bound to the .ui asset so the Game panel renders that
     * layout while the object is active. No .ui asset is created on disk.
     *
     * @param uiAssetUuid .ui asset UUID to display. When empty, the .ui asset
     *                    currently selected in the Project panel is used.
     */
    void createUiObject(const kString &uiAssetUuid = "");

    // --- Lighting / probes --------------------------------------------------
    void createLightProbeGroup();
    void createReflectionProbeGroup();
    void createLightProbe();
    void createReflectionProbe();

    kLightProbeGroup *getSelectedLightProbeGroup();
    kReflectionProbeGroup *getSelectedReflectionProbeGroup();
    void addLightProbeToSelectedGroup();
    void autoAddLightProbesToSelectedGroup();
    void clearLightProbesInSelectedGroup();
    void addReflectionProbeToSelectedGroup();
    void autoAddReflectionProbesToSelectedGroup();
    void clearReflectionProbesInSelectedGroup();

    /**
     * @brief Bake lightmaps and probes for the current world.
     *
     * By default the bake runs on a worker thread so the editor stays
     * responsive; call updateLightingBake() each frame and
     * drawLightingBakeOverlay() to show the modal progress bar. Pass
     * @p blocking = true to run the bake inline on the calling thread (used by
     * MCP tool calls that need the result immediately).
     */
    void generateLighting(bool blocking = false);
    /** @brief Advances a background lighting bake and applies its result when finished. */
    void updateLightingBake();
    /** @brief Draws the modal "Baking Lighting" progress overlay while a bake is active. */
    void drawLightingBakeOverlay();
    /** @brief True while a background lighting bake is running. */
    bool isLightingBakeActive() const { return lightingBakeActive; }
    /** @brief Requests cancellation of the active lighting bake. */
    void cancelLightingBake();
    void clearLightmaps();
    void clearLightProbes();
    void clearReflectionProbes();

    /** @brief Load/save the per-project lighting settings file. */
    void ensureLightingSettingsLoaded();
    void saveLightingSettings();

    /** @brief Recompute cache-statistics fields from Library/Lighting. */
    void refreshLightingCacheInfo();

    /** @brief Re-apply baked lightmaps/probes after a world was loaded. */
    bool applyLightingCacheToScene();

    /**
     * @brief Sets the decal's material to a fresh built-in material of the
     *        given shader type ("flat", "pbr" or "phong").
     *
     * Clears any assigned .mat UUID so the built-in material takes effect.
     * @param decal Target decal object.
     * @param type  Shader type marker.
     * @return true on success.
     */
    bool applyDecalShaderType(kDecal *decal, const kString &type);

    /**
     * @brief Marks a decal's projected geometry as dirty so the renderer
     *        rebuilds it on the next frame.
     *
     * Useful after moving the surface a decal is projected onto, since the
     * editor cannot cheaply detect arbitrary mesh transform changes.
     * @param decal Target decal object.
     */
    void rebuildDecal(kDecal *decal);

    // --- Publish ------------------------------------------------------------

    /** @brief Per-platform publish configuration. */
    struct PlatformPublishSettings
    {
        bool enabled = true;
        std::string gameName = "Game";
        std::string title = "My Game";
        int width = 1280;
        int height = 720;
        bool fullscreen = false;
        std::string outputDir;
        std::string templateDir;
        std::string iconPath;
        std::string compression = "Default";
        // Android
        std::string packageName = "com.kemena.game";
        std::string versionName = "1.0.0";
        int versionCode = 1;
        std::string orientation = "Landscape";
    };

    /** @brief Global publish settings for the project. */
    struct PublishSettings
    {
        PlatformPublishSettings platforms[4];  ///< 0=Windows, 1=Android, 2=macOS, 3=Linux
        std::vector<std::string> includeWorlds; ///< World file paths to package
        std::string defaultLevel;               ///< First world to load (relative path)
        std::string templateDir;                ///< Global template dir fallback
    };

    /** @brief Physical device type a named input action can be bound to. */
    enum InputBindingDevice
    {
        INPUT_BINDING_KEYBOARD = 0, ///< Keyboard key (K_KEY_*).
        INPUT_BINDING_MOUSE = 1,    ///< Mouse button (K_MOUSEBUTTON_*).
        INPUT_BINDING_GAMEPAD = 2,  ///< Gamepad button (K_GAMEPAD_BUTTON_*).
    };

    /** @brief A single named input action and the physical input it is bound to. */
    struct InputActionBinding
    {
        std::string name;                          ///< Logical action name (e.g. "Jump").
        int device = INPUT_BINDING_KEYBOARD;       ///< Which device the binding refers to.
        int binding = 0;                           ///< Device-specific binding code.
    };

    /** @brief Global named-input (key binding) settings for the project. */
    struct InputSettings
    {
        std::vector<InputActionBinding> actions;   ///< Ordered list of named actions.
    };

    /** @brief Global object-tag settings for the project (like Unity's tags). */
    struct TagSettings
    {
        std::vector<std::string> tags; ///< Ordered list of user-defined tags.
    };

    /** @brief Global physics-layer settings for the project (like Unity's layers). */
    struct LayerSettings
    {
        std::vector<std::string> layers; ///< Ordered list of user-defined physics layers.
    };

    /**
     * @brief One named native OS cursor.
     *
     * Each platform slot stores a cursor image path (relative to the project
     * Assets folder when possible, so it is packaged with the game). Windows
     * supports .ico/.png/.bmp, the other platforms .png/.bmp. The native OS
     * cursor is rendered by the operating system, not the engine.
     */
    struct CursorDef
    {
        std::string name;    ///< Cursor name scripts/logic graphs refer to.
        std::string windows; ///< Windows cursor file (.ico / .png / .bmp).
        std::string mac;     ///< macOS cursor file (.png / .bmp).
        std::string linux;   ///< Linux cursor file (.png / .bmp).
        std::string android; ///< Android cursor file (.png / .bmp).
        std::string ios;     ///< iOS cursor file (.png / .bmp).
    };

    /** @brief Project native OS cursor definitions (Project Settings -> Cursors). */
    struct CursorSettings
    {
        std::vector<CursorDef> cursors; ///< Ordered list of named cursors.
    };

    PublishSettings publishSettings;
    InputSettings inputSettings;
    TagSettings tagSettings;
    LayerSettings layerSettings;
    CursorSettings cursorSettings;
    kInputManager *inputManager = nullptr; ///< Named input manager for Play mode (owned by Manager).
    bool showPublishDialog = false;
    bool showProjectSettings = false;
    int publishPlatform = 0;              ///< Platform selected in the Publish dialog.
    std::string lastPublishMessage;       ///< Result of the last publish attempt.
    bool publishAllowDialogs = true;      ///< False for scripted publishes (no folder pickers).

    // Legacy export settings (kept for backward compat)
    struct ExportSettings
    {
        int platform = 0;
        std::string gameName = "Game";
        std::string title = "My Game";
        int width = 1280;
        int height = 720;
        bool fullscreen = false;
        std::string outputDir;
        std::string templateDir;
        std::string iconPath;
    };
    ExportSettings exportSettings;
    bool showExportDialog = false;

    /**
     * @brief Legacy export function — builds a distributable game using the
     *        old ExportSettings struct. Kept for backward compatibility with
     *        the Build Settings dialog.
     * @return true on success.
     */
    bool exportGame(const ExportSettings &settings);

    /**
     * @brief Publishes the project for a single platform.
     * @param platformIdx 0=Windows, 1=macOS, 2=Linux.
     * @return true on success.
     */
    bool publishGame(int platformIdx);

    /**
     * @brief Collects asset paths referenced by a world file (JSON).
     * @param worldPath Path to the .world file.
     * @param outAssets Receives relative asset paths (e.g. "Library/ImportedAssets/<uuid>.glb").
     */
    void collectWorldAssetPaths(const fs::path &worldPath, std::set<kString> &outAssets);

    /** @brief Loads publish settings from project config. */
    void loadPublishSettings();

    /** @brief Saves publish settings to project config. */
    void savePublishSettings();

    /** @brief Loads named input bindings from project config. */
    void loadInputSettings();

    /** @brief Saves named input bindings to project config. */
    void saveInputSettings();

    /** @brief Rebuilds the input manager's action bindings from inputSettings. */
    void applyInputBindings();

    /** @brief Advances the input manager (call once per frame while Playing). */
    void stepInput();

    // --- Tags & physics layers --------------------------------------------

    /** @brief Loads the project's object-tag list from config. */
    void loadTagSettings();

    /** @brief Saves the project's object-tag list to config. */
    void saveTagSettings();

    /** @brief Loads the project's physics-layer list from config. */
    void loadLayerSettings();

    /** @brief Saves the project's physics-layer list to config. */
    void saveLayerSettings();

    // --- Native OS cursors -------------------------------------------------

    /** @brief Loads the project's named cursor definitions from config. */
    void loadCursorSettings();

    /** @brief Saves the project's named cursor definitions to config. */
    void saveCursorSettings();

    /**
     * @brief Registers the loaded cursor definitions with the SDK cursor manager
     *        (base path = project Assets folder) so scripts can select them by name.
     */
    void applyCursorSettings();

    /**
     * @brief Adds a tag to the project's tag list (deduplicated, non-empty).
     * @param name New tag name.
     * @return true if the tag was added.
     */
    bool addTag(const std::string &name);

    /**
     * @brief Removes a tag from the project's tag list.
     * @param name Tag name to remove.
     */
    void removeTag(const std::string &name);

    /**
     * @brief Adds a layer to the project's physics-layer list (deduplicated,
     *        non-empty, capped at kMaxPhysicsLayers).
     * @param name New layer name.
     * @return true if the layer was added.
     */
    bool addLayer(const std::string &name);

    /**
     * @brief Removes a layer from the project's physics-layer list.
     * The built-in "Default" layer cannot be removed.
     * @param name Layer name to remove.
     */
    void removeLayer(const std::string &name);

    /// True while the Tag editor modal is open.
    bool showTagEditor = false;
    /// True while the physics-layer editor modal is open.
    bool showLayerEditor = false;
    /// Input buffer for the "new tag" field in the tag editor.
    char newTagBuf[64] = "";
    /// Input buffer for the "new layer" field in the layer editor.
    char newLayerBuf[64] = "";

    /// Pending request to show the Cinematic Editor panel.
    bool pendingOpenAnimationEditor = false;
    /// Pending request to show the Particle Editor panel (consumed by main.cpp).
    bool pendingOpenParticleEditor = false;

    // --- Navigation baking --------------------------------------------------
    void bakeNavMesh(kObject *navObj);
    void clearNavMesh(kObject *navObj);
    void clearAllNavMeshes();
    bool isNavMeshBaked(kObject *navObj) const;
    kNavMesh *getBakedNavMesh(kObject *navObj) const;

    // --- Asset creation -----------------------------------------------------
    void selectProjectAssetByPath(const fs::path &filePath);

    /**
     * @brief Draws the asset-creation menu items shared by every "Create" menu.
     *
     * The top Assets > Create menu and the Project panel's right-click Create
     * menu both call this so they always offer the same asset types. Must be
     * called inside an already-open ImGui menu; each item runs the matching
     * create function (which checks projectOpened itself).
     *
     * @return True when an item was activated and an asset was created.
     */
    bool drawAssetCreateMenuItems();

    void createNewMaterial();
    void createNewVolumeMaterial();
    void createNewFolder();
    void createNewShader();
    void createNewRawShader();
    void createNewScript();
    void createNewLogicGraph();
    void createNewAnimator();
    void createNewAnimation();
    void createNewParticle();
    void createNewGui();
    void createNewAnimationFromMesh(const kString &meshUuid, const fs::path &meshPath);

    /**
     * @brief Creates a lightweight instanced-copy asset (.inst) for a mesh.
     *
     * The generated JSON file records the source mesh's UUID and file name so
     * the instance can reuse its geometry, thumbnail and import settings while
     * remaining a distinct project asset. Hardware instancing can then treat
     * every .inst referencing the same source mesh as a single shared mesh.
     *
     * @param meshUuid UUID of the source mesh asset.
     * @param meshPath Filesystem path of the source mesh (used to pick the
     *                 destination folder and file name).
     */
    void createMeshInstance(const kString &meshUuid, const fs::path &meshPath);

    /**
     * @brief Resolves the source mesh UUID recorded in a .inst asset.
     * @param instUuid UUID of the instanced-copy asset.
     * @return Source mesh UUID, or an empty string when @p instUuid is not a
     *         mesh instance / its file cannot be read.
     */
    kString getMeshInstanceSourceUuid(const kString &instUuid) const;

    void deleteAssets(const std::vector<fs::path> &paths);
    void reimportAsset(const kString &uuid);
    bool renameAsset(const fs::path &oldPath, const kString &newName);
    bool duplicateAsset(const fs::path &srcPath);
    bool moveAsset(const fs::path &srcPath, const fs::path &destDir);
    kString getCurrentDirPath();
    void openFolder(kString name);
    void closeFolder();
    bool newProject();
    bool openProject();
    bool newWorld();
    bool openProjectFromPath(const kString &path);

    // --- New Project Dialog --------------------------------------------------
    bool showNewProjectDialog = false;   ///< When true, the New Project dialog is displayed.
    kString newProjectNameInput = "New Project"; ///< Project name text field buffer.
    fs::path newProjectDirInput;         ///< Directory path text field buffer.
    bool newProjectCreateFolder = true;  ///< Create a subfolder named after the project.
    void drawNewProjectDialog();         ///< Renders the New Project modal dialog.
    bool executeNewProject(const kString& name, const fs::path& dir, bool createFolder);

    // Recent projects
    std::vector<kString> recentProjects;
    void loadRecentProjects();
    void saveRecentProjects();
    void addRecentProject(const kString &path);

    // Per-project config
    void saveProjectConfig();
    fs::path loadLastWorldPath() const;

    /** @brief Persists the game panel's aspect-ratio selection to project config. */
    void saveGamePanelSettings();

    /** @brief Restores the game panel's aspect-ratio selection from project config. */
    void loadGamePanelSettings();
    void checkAssetChange();
    void refreshWindowTitle();
    void closeEditor();
    void clearWorld(bool forced = false);
    void resetToFreshWorld();

    /**
     * @brief Deletes every object in the active game scene (editor Clear Scene).
     *
     * Keeps the scene itself (and the editor scene) alive. Play is stopped
     * first so physics/script runtimes never touch freed objects.
     */
    void clearActiveSceneObjects();

    /**
     * @brief Merges another .world file's scenes into the open world.
     *
     * Editor-side implementation of the logic graph's "Merge World" request:
     * loads the file through the standalone loader into a temporary world and
     * adopts its scenes and cameras. Relative paths ("Assets/...") resolve
     * against the project folder.
     *
     * @param path Absolute path, project-relative path, or "Assets/..." path.
     * @return true when at least one scene was merged.
     */
    bool mergeWorldFile(const kString &path);
    void deleteObjectRecursive(kObject *node);
    void saveWorld();
    void saveWorldAs(const kString &path);
    void saveWorldAs();
    kString promptWorldSavePath();
    void applyDefaultSkybox(kScene *target);
    /** Builds the default skybox for the prefab scene, in the prefab driver's
     *  context and with the prefab asset manager (see the note in the impl). */
    void applyDefaultSkyboxToPrefab();
    void loadWorld(const kString &path);

    /**
     * @brief Queues a .world file to be loaded incrementally.
     *
     * Unlike the synchronous loadWorld(), this returns immediately; the actual
     * load is advanced a little each frame by updateWorldLoading() so the editor
     * keeps rendering a progress overlay instead of freezing on large scenes.
     * The request is ignored while a load is already in progress.
     *
     * @param path Absolute path to the .world file.
     */
    void requestLoadWorld(const kString &path);

    /**
     * @brief Advances the pending incremental world load.
     *
     * Call once per frame from the main loop, with the world renderer's driver
     * current (object/terrain creation uploads GPU resources). Work is capped by
     * a small per-frame time budget.
     */
    void updateWorldLoading();

    /** @brief Draws the modal "Loading World" progress overlay if a load is active. */
    void drawWorldLoadingOverlay();

    /** @brief True while a deferred world load is in progress. */
    bool isWorldLoading() const { return worldLoading; }

    void loadDefaultWorldInto(kScene *target);
    void loadDefaultWorkspace();
    void loadProjectWorkspace();

    /**
     * @brief Writes the files currently open in the graph editor panels
     *        (Logic Graph, Animator, Shader Graph, Cinematic) to a workspace ini.
     *
     * Only panels that are currently visible and have a file loaded are written.
     * Paths are stored relative to the project so the workspace stays portable.
     */
    void saveOpenEditorFiles(const fs::path &workspacePath);

    /**
     * @brief Re-opens the graph editor files recorded in a workspace ini.
     *
     * Called right after a project workspace layout is loaded so the editor
     * panels show the same files they had when the project was saved.
     */
    void restoreOpenEditorFiles(const fs::path &workspacePath);

    // --- Prefabs ------------------------------------------------------------
    bool saveSelectedAsPrefab(const kString &prefabName);
    kObject *instantiatePrefabInScene(const fs::path &prefabPath);

    /**
     * @brief Spawns a .prefab instance at an explicit transform.
     *
     * Used by the terrain foliage brush, which places many instances per stroke.
     * Unlike instantiatePrefabInScene() this does not select the new instance,
     * refresh the Hierarchy or push an undo command — the caller batches a whole
     * stroke into a single FoliagePaintCommand. The prefab template JSON is
     * cached per file so repeated spawns (dozens per stroke) do not re-parse the
     * same .prefab from disk every time.
     *
     * @param prefabPath Path to the .prefab asset.
     * @param position   World-space position of the instance root.
     * @param rotation   World-space rotation of the instance root.
     * @param scale      World-space scale of the instance root.
     * @return The instance root, or nullptr on failure.
     */
    kObject *spawnPrefabInstanceAt(const fs::path &prefabPath,
                                   const kVec3 &position,
                                   const kQuat &rotation,
                                   const kVec3 &scale);

    /**
     * @brief Loads a .prefab's instantiated hierarchy into an arbitrary preview
     *        scene/world for embedded previews (e.g. the Inspector's prefab viewer).
     *
     * Objects are created with the editor asset manager and added to
     * @p targetScene. The caller owns the returned subtree and must delete it
     * (e.g. Manager::deleteObjectRecursive) after detaching it from the scene.
     *
     * @return The prefab root, or nullptr on failure.
     */
    kObject *loadPrefabPreview(const fs::path &prefabPath, kScene *targetScene, kWorld *targetWorld);

    void editPrefab(const fs::path &prefabPath);
    void closePrefabEditor(bool saveChanges);

    // --- Prefab editor settings & apply/revert ------------------------------
    /** Serializes prefabSceneSettings to JSON (matches the .prefab "settings" block). */
    nlohmann::json prefabSceneSettingsToJson() const;
    /** Applies a parsed "settings" object onto prefabSceneSettings (missing keys keep defaults). */
    void prefabSceneSettingsFromJson(const nlohmann::json &j);
    /** Pushes prefabSceneSettings onto the prefab scene, sun light and preview camera. */
    void applyPrefabSceneSettings();
    /** Writes the .prefab file (subtree + settings) and resets the clean baseline. */
    bool saveEditingPrefabFile();
    /** Whether the prefab subtree or its settings diverge from the last saved state. */
    bool computePrefabEditorModified();
    /** Refreshes every instance of a prefab in the currently open world (if any). */
    void reloadOpenWorldForPrefab(const kString &prefabUuid);
    /** Saves the prefab editor's changes and reloads its instances in the open world. */
    void applyPrefabEditorChanges();
    /** Discards the prefab editor's unsaved changes by reloading from disk. */
    void revertPrefabEditorChanges();

    bool prefabEditing = false;
    fs::path editingPrefabPath;
    kPrefab editingPrefab;

    // --- Prefab's own isolated world, scene, camera, renderer, and asset manager ---
    // The prefab editor uses a completely separate rendering pipeline from the
    // game world — its own kWorld, kScene, kCamera, kRenderer, and kAssetManager.
    // This keeps prefab editing independent from the main scene graph.
    kWorld        *prefabWorld        = nullptr;  ///< Standalone world for the prefab editor.
    kScene        *prefabScene        = nullptr;  ///< Scene containing the prefab subtree being edited.
    kCamera       *prefabCamera       = nullptr;  ///< Camera for the prefab editor viewport.
    kRenderer     *prefabRenderer     = nullptr;  ///< Dedicated renderer for the prefab panel (own FBO, own driver).
    kRenderer     *particleRenderer   = nullptr;  ///< Dedicated renderer for the Particle Editor preview window.
    kAssetManager *prefabAssetManager = nullptr;  ///< Asset manager for the prefab world (loads shaders/textures).
    kObject       *prefabRoot         = nullptr;  ///< Root object of the prefab subtree being edited.
    kScene        *prefabEditorScene  = nullptr;  ///< Editor overlay scene (grid) duplicated for the prefab panel.

    // --- Prefab editor scene settings -------------------------------------
    // Editable, persisted-with-the-prefab rendering/preview options surfaced by
    // the Prefab panel's top toolbar: lighting, sky, sky ambient and the
    // preview camera. Stored in the .prefab file's top-level "settings" object
    // so kPrefab's own {type,uuid,name,root} format stays unchanged.
    struct PrefabSceneSettings
    {
        // Lighting
        bool  sunEnabled = true;            ///< Whether the default sun light is active.
        float sunPower = 1.5f;              ///< Sun light intensity.
        kVec3 sunDiffuse = kVec3(1.0f);     ///< Sun light colour.
        float sunPitch = -35.0f;            ///< Sun rotation pitch (degrees).
        float sunYaw = -45.0f;              ///< Sun rotation yaw (degrees).
        kVec3 ambientColor = kVec3(0.1f);   ///< Scene ambient colour.
        // Sky
        bool  skyboxEnabled = true;         ///< Whether the skybox is rendered.
        // Sky ambient
        bool  skyAmbientEnabled = false;    ///< Image-based ambient from the skybox.
        float skyAmbientStrength = 1.0f;    ///< Skybox ambient multiplier.
        // Preview camera
        float camFOV = 60.0f;               ///< Prefab preview camera field of view.
        float camNearClip = 0.1f;           ///< Prefab preview camera near plane.
        float camFarClip = 10000.0f;        ///< Prefab preview camera far plane.
        float camOrbitDistance = 9.0f;      ///< Prefab preview camera orbit distance.
    };

    PrefabSceneSettings prefabSceneSettings;          ///< Current (edited) settings.
    kLight *prefabSunLight = nullptr;                 ///< Default sun light in the prefab scene.
    nlohmann::json prefabBaselineRoot;                ///< Serialized subtree at open/apply time.
    nlohmann::json prefabBaselineSettings;            ///< Settings at open/apply time.
    bool  prefabEditorModified = false;               ///< Whether unsaved prefab edits exist.
    kVec3 prefabOrbitPivot = kVec3(0.0f, 1.0f, 0.0f); ///< Prefab preview camera orbit pivot.
    float prefabOrbitDistance = 9.0f;                 ///< Prefab preview camera orbit distance.

    // --- Game panel's dedicated renderer -------------------------------------
    // The in-editor game view shares the world/scene with the World panel, but
    // must render from the game camera. kRenderer always renders
    // world->getMainCamera(), and the World panel already drives that camera
    // with the editor camera earlier in the frame, so the game view needs its
    // OWN kRenderer (own FBO/driver, shared GL resources) — mirroring the
    // prefab panel. This is the "rendererGame" instance the startup comment
    // described; it replaces the stopgap kOffscreenRenderer the game panel
    // used to create, which lacked the main renderer's shadow/camera handling.
    kRenderer     *gameRenderer       = nullptr;  ///< Dedicated renderer for the game panel (own FBO, own driver).

    // --- Audio preview -------------------------------------------------------
    kAudioManager *audioPreviewManager = nullptr;
    kAudio        *audioPreviewClip     = nullptr; ///< Currently-previewing clip (nullptr when idle).
    kString        audioPreviewSourceUuid;          ///< UUID of the audio source whose clip is previewing.
    kString        audioPreviewAssetUuid;           ///< UUID of the project audio asset being previewed ("" when idle).
    void startAudioPreview(kAudioSource &src);
    void startAudioPreviewByUuid(const kString &audioUuid);
    void stopAudioPreview();
    bool isAudioPreviewPlaying() const;
    bool isAudioAssetPreviewPlaying() const;

    /**
     * @brief Resolves an audio asset UUID to a playable filesystem path.
     *
     * Public wrapper over the private resolver so panels (particle editor,
     * cinematic editor) can populate runtime paths when authoring audio cues.
     */
    fs::path resolveAudioAssetPath(const kString &audioUuid);

    // --- Global audio volume settings ---------------------------------------
    float globalVolume      = 1.0f; ///< Master output volume.
    float globalSoundVolume = 1.0f; ///< Sound effects volume (includes UI sounds).
    float globalMusicVolume = 1.0f; ///< Music volume (not applied to UI sounds).

    /**
     * @brief Plays a project audio asset once as a 2D UI sound.
     *
     * Output volume is globalVolume * globalSoundVolume; globalMusicVolume is
     * intentionally ignored.
     */
    void playUiSound(const kString &audioUuid);

    kAudioManager *uiSoundManager = nullptr;
    std::unordered_map<kString, kAudio *> uiSoundClips;

    // --- In-game audio (runtime playback during Game panel play) ------------
    /**
     * @brief Tracks a loaded game-audio clip together with its owning object
     *        so position can be updated every frame for spatialized sources.
     */
    struct GameAudioEntry
    {
        kAudio  *clip   = nullptr;  ///< Loaded audio clip.
        kObject *object = nullptr;  ///< Owning scene object (for position updates).
        bool     spatialize = false; ///< Whether 3D spatialization is enabled.
        float    volume     = 1.0f;  ///< Base volume (kept for cross-fade re-application).
        float    pitch      = 1.0f;  ///< Pitch (kept for cross-fade re-application).
        bool     loop       = false; ///< Looping flag (kept for cross-fade re-application).
        int      attenuationModel = 2;
        float    minDistance = 1.0f;
        float    maxDistance = 100.0f;
        float    fadeOut    = 0.0f;  ///< Fade-out duration used when playback stops.
        kString  crossFadeTarget;    ///< Audio asset UUID to cross-fade to at clip end.
        float    crossFadeDuration = 0.0f;
        bool     crossFaded = false; ///< True once the cross-fade target was started.
    };

    kAudioManager          *gameAudioManager = nullptr;
    std::vector<GameAudioEntry> gameAudioEntries;    ///< All audio clips started for the current play session.
    std::vector<kAudio *>   gameAudioRetired;        ///< Clips fading out after a stop/cross-fade (reclaimed later).
    bool                    gameAudioHasSpatial = false; ///< True if any game audio entry uses 3D spatialization.

    /**
     * @brief Iterates the active world/scene, loads and starts every
     *        kAudioSource with isActive && playOnAwake == true.
     */
    void startGameAudio();

    /** @brief Stops and unloads all in-game audio clips started by startGameAudio(). */
    void stopGameAudio();

    /** @brief Pauses every in-game audio clip (keeps the cursor so it can resume). */
    void pauseGameAudio();

    /** @brief Resumes every in-game audio clip paused by pauseGameAudio(). */
    void resumeGameAudio();

    /**
     * @brief Called every frame while the game is playing.
     *
     * Updates the audio listener position from the game camera (if any
     * spatialized source exists) and the world-space position of each
     * spatialized audio source.
     * @param gameCamera  The camera used for the game view (may be nullptr).
     */
    void updateGameAudio(kCamera *gameCamera);

    // --- Animator controllers (runtime, during Game panel play) --------------
    void startAnimators();
    void stopAnimators();
    void stepAnimators(float dt);

    /**
     * @brief Sets a named controller variable on every running runtime animator.
     *
     * When @p graphUuid is non-empty only animators parsed from that .animator
     * asset are touched. Used by the Animator editor's live blend-parameter
     * preview sliders so scrubbing re-blends the running controller instantly.
     */
    void setRuntimeAnimatorVariable(const std::string &graphUuid, const std::string &name, float value);

    /**
     * @brief Reads a running controller variable, or @p fallback when none runs.
     *
     * Mirrors setRuntimeAnimatorVariable() so the preview slider can seed itself
     * from the value the controller is actually using this frame.
     */
    float getRuntimeAnimatorVariable(const std::string &graphUuid, const std::string &name, float fallback) const;

    std::vector<RuntimeAnimator> runtimeAnimators; ///< Active animator controllers for the current play session.

    // --- Ingame UI (.ui) objects ---------------------------------------------
    /**
     * @brief Returns the scene-object UUID -> .ui asset UUID registry.
     *
     * Populated when a .ui asset is dropped into the Hierarchy or World panel
     * (see instantiateAssetFromUuid) and restored when a world file is loaded.
     * The Game panel renders the referenced layout for every *active* object
     * that has an entry here.
     */
    const std::unordered_map<kString, kString>& getObjectUiAssets() const;

    /** @brief Records (or clears, with an empty UUID) the .ui asset shown by an object. */
    void setObjectUiAsset(const kString& objectUuid, const kString& uiAssetUuid);

    /** @brief Returns the .ui asset UUID shown by a scene object ("" when none). */
    kString getObjectUiAsset(const kString& objectUuid) const;

    // --- Particle (.particle) objects ----------------------------------------
    /**
     * @brief Returns the scene-object UUID -> .particle asset UUID registry.
     *
     * Particle emitter properties are authored in the Particle Editor, not in
     * the Inspector. A scene object only stores a link to its .particle asset;
     * the runtime descriptors on the object are rebuilt from that file. The
     * registry is round-tripped through the world file as an extra
     * "particle_asset" key per object (like the .ui link).
     */
    const std::unordered_map<kString, kString>& getObjectParticleAssets() const;

    /** @brief Records (or clears, with an empty UUID) the .particle asset an object plays. */
    void setObjectParticleAsset(const kString& objectUuid, const kString& particleAssetUuid);

    /** @brief Returns the .particle asset UUID played by a scene object ("" when none). */
    kString getObjectParticleAsset(const kString& objectUuid) const;

    /** @brief Clears the whole .particle object registry (called on world load/reset). */
    void clearObjectParticleAssets();

    /** @brief Finds the project asset UUID for an asset file path ("" when unknown). */
    kString findAssetUuidByFilePath(const std::string& filePath) const;

    /** @brief Builds the runtime emitters of a .particle asset ("" / empty on failure). */
    std::vector<kParticle> buildParticleEmittersFromAsset(const kString& particleAssetUuid);

    /**
     * @brief Replaces an object's particle components with the asset's emitters.
     *
     * Used when a .particle file is saved in the Particle Editor so scene
     * objects linked to it pick up the new emitter parameters immediately.
     */
    bool refreshObjectParticlesFromAsset(const kString& objectUuid);

    /** @brief Re-syncs every scene object linked to @p particleAssetUuid from its file. */
    void refreshParticleAsset(const kString& particleAssetUuid);

    /** @brief Re-syncs every linked scene object's particle components from its asset. */
    void refreshAllObjectParticlesFromAssets();

    /** @brief Opens a .particle asset in the Particle Editor and shows its panel. */
    void openParticleAssetInEditor(const kString& particleAssetUuid);

    /** @brief Called after the Particle Editor writes a .particle file to disk. */
    void onParticleAssetSaved(const std::string& filePath);

    /** @brief Presentation/interaction options for an Ingame UI object. */
    struct UiObjectSettings
    {
        bool  worldSpace       = false; ///< Render the layout on a 3D plane in the scene.
        bool  interactive      = true;  ///< Project Game-view pointer events onto the plane.
        float pixelsPerUnit    = 512.0f;///< Render-target pixels per world unit.
        bool  canvasBackground = false; ///< Fill the panel with the layout's canvasColor.
    };

    /** @brief Returns the 3D-GUI settings for a UI object (defaults when unset). */
    UiObjectSettings getUiObjectSettings(const kString& objectUuid) const;

    /** @brief Stores the 3D-GUI settings for a UI object. */
    void setUiObjectSettings(const kString& objectUuid, const UiObjectSettings& settings);

    // --- Runtime UI text and typewriter effect ------------------------------
    /**
     * @brief Sets a per-instance runtime text override for one widget.
     *
     * The .ui asset itself is not modified. Any active typewriter effect on the
     * widget is cancelled, so the new text is shown in full; call
     * playUiTypewriter() afterwards to animate it.
     */
    bool setUiWidgetText(const kString& objectUuid, int widgetId, const std::string& text);

    /** @brief Starts (or restarts) the typewriter effect for a Text widget. */
    bool playUiTypewriter(const kString& objectUuid, int widgetId);

    /** @brief Reveals the full text of a Text widget immediately. */
    bool completeUiTypewriter(const kString& objectUuid, int widgetId);

    /** @brief True while a typewriter effect is actively revealing text. */
    bool isUiTypewriterPlaying(const kString& objectUuid, int widgetId) const;

    /** @brief Advances all active typewriter effects by @p dt seconds. */
    void updateUiRuntime(float dt);

    /** @brief Clears script-set text and typewriter state for every UI object. */
    void clearUiRuntimeState();

    /**
     * @brief Builds the per-widget text override map for runtime rendering.
     *
     * Includes script-set text and the currently revealed typewriter prefix.
     */
    void buildUiRuntimeTextMap(const kString& objectUuid,
                               GuiWidgetRuntimeTextMap& out);

    /** @brief Registers the editor's UI text/typewriter script functions. */
    void registerUiScriptFunctions();

    /** @brief Clears the whole .ui object registry (called on world load/reset). */
    void clearObjectUiAssets();

    /**
     * @brief Loads (and caches) the parsed .ui layout for a .ui asset UUID.
     *
     * The cache re-reads the file when its modification time changes, so edits
     * made in the Ingame UI editor show up live in the Game panel.
     *
     * @return Shared layout, or nullptr when the asset cannot be resolved/parsed.
     */
    std::shared_ptr<GuiLayout> getGuiLayoutForAsset(const kString& uiAssetUuid);

    std::unordered_map<kString, std::shared_ptr<GuiLayout>> guiLayoutCache; ///< Parsed .ui layouts, keyed by asset UUID.
    std::unordered_map<kString, fs::file_time_type> guiLayoutCacheMtime;     ///< File mtime per cached .ui asset (live reload).

    // --- Drag-and-drop helpers ----------------------------------------------
    kObject *instantiateAssetFromUuid(const kString &assetUuid, const kVec3 &positionHint = kVec3(0));
    fs::path findAssetPathByUuid(const kString &assetUuid);
    void reparentObject(const kString &uuid, const kString &newParentUuid);
    void reorderBefore(const kString &uuid, const kString &siblingUuid);
    kObject *findPrefabInstanceRoot(kObject *obj);
    bool createPrefabFromSelection();
    bool createPrefabFromObject(const kString& objectUuid, const fs::path& targetDir);
    bool applyPrefabInstance(kObject *instanceRoot);
    void refreshAllPrefabInstances(const kString &prefabUuid);
    void unpackPrefabInstance(kObject *instanceRoot);

    /** @brief Checks if a prefab instance has modifications (excluding transform). */
    bool isPrefabDirty(kObject *instanceRoot);

    /** @brief Reverts a prefab instance to match its source prefab file (preserving transform). */
    void revertPrefabInstance(kObject *instanceRoot);

    /** @brief Clears the cached prefab templates, forcing a re-read on next dirty check. */
    void clearPrefabTemplateCache();

    /**
     * @brief Destroys the current subtree rooted at rootUuid and rebuilds it from a serialized JSON snapshot.
     *
     * Used by the revert undo/redo lambda to swap between dirty and clean states
     * while preserving per-instance properties (transform, parent, selection).
     */
    void replacePrefabSubtree(const kString &rootUuid,
                              const nlohmann::json &stateJson,
                              kScene *targetScene,
                              kObject *parent, kObject *nextSibling,
                              const kVec3 &pos, const kQuat &rot, const kVec3 &scl,
                              const kString &name, bool active,
                              const kString &prefabUuid,
                              bool restoreSelection, bool restoreInList,
                              const kString &selectedDescendantUuid);
    bool applyMaterialToObject(kObject *obj, const fs::path &materialPath,
                               const kString &materialUuid = "");
    kMaterial *buildMaterialFromJson(const nlohmann::json &matJson);
    kTexture2D *getProjectTexture(const kString &textureUuid, const kString &uniformName);
    kTexture3D *getProjectVolume(const kString &volumeUuid, const kString &uniformName);
    bool reimportTexture(const kString &textureUuid);
    /**
     * @brief Monotonic counter bumped whenever cached GPU textures are dropped.
     *
     * Panels that cache raw texture ids (e.g. the Ingame UI editor) watch this to
     * invalidate their own caches after a reimport / reload.
     */
    uint64_t textureReloadGeneration = 0;
    bool reimportMesh(const kString &meshUuid);

    /**
     * @brief Re-converts an audio asset into Library/ImportedAssets with its
     *        current import settings (crop, fades, volume, normalize, pitch).
     *
     * Reads the settings from the Library metadata, backed by the git-tracked
     * import-settings store, regenerates the waveform thumbnail, and drops any
     * cached preview/UI-sound clip so the next play uses the new WAV.
     *
     * @param audioUuid Audio asset UUID as tracked in the asset registry.
     * @return True when the clip was converted and written successfully.
     */
    bool reimportAudio(const kString &audioUuid);

    void processPendingMeshReloads();

    /**
     * @brief Refreshes live world/scene objects that reference a re-imported asset.
     *
     * A Reimport from the project panel goes through @ref reimportAsset, which
     * performs the conversion on the import worker thread. This is the counterpart
     * the inspector's synchronous @ref reimportMesh / @ref reimportTexture already
     * do: it makes the open world/scene reflect the freshly converted asset.
     *
     * Meshes are queued into @ref pendingMeshReloads (rebuilt next frame by
     * @ref processPendingMeshReloads); images drop their cached GPU textures and
     * rebuild materials; materials and shaders rebuild the stored materials.
     * Assets with no live scene representation (audio, world, ...) are ignored.
     *
     * @param uuid Asset UUID as tracked in the asset registry.
     */
    void applyAssetReload(const kString &uuid);

    /**
     * @brief Whether the currently open world/scene references an asset.
     *
     * Used to decide if finishing an import (see @ref drawImportPopup) should
     * refresh live scene objects. It checks the direct references a scene
     * object can carry — mesh reference, assigned material, prefab link and
     * animator — and, for images and shaders, resolves each distinct material's
     * .mat file and looks for the asset UUID among its texture / shader
     * references. When prefab editing is active the prefab world's scenes are
     * searched as well.
     *
     * @param uuid Asset UUID as tracked in the asset registry.
     * @return true when at least one live object depends on the asset.
     */
    bool isAssetReferencedByOpenScene(const kString &uuid);

    /**
     * @brief Records an asset's import settings in the git-tracked settings store.
     *
     * Called by the inspector when the user applies new mesh/texture import
     * settings. Writes the settings (plus the asset's UUID/type/checksum) into
     * `Config/import_settings.json` immediately, so the values survive a project
     * move through git even when the project's Library/ folder is gitignored.
     *
     * @param uuid Asset UUID as tracked in the asset registry.
     * @param meta Metadata object holding the settings that were just applied.
     */
    void publishImportSettings(const kString &uuid, const nlohmann::json &meta);

    /**
     * @brief Reads the bone-mask groups authored on a mesh asset.
     *
     * Merges the mesh's Library metadata with the git-tracked import-settings
     * store (so groups survive a project move) and returns each group's name and
     * its resolved bone list. Returns an empty vector when the asset defines no
     * masks or cannot be resolved.
     *
     * @param meshUuid UUID of the mesh asset.
     */
    std::vector<BoneMaskGroup> getMeshMaskGroups(const kString &meshUuid);

    std::vector<kString> pendingMeshReloads;

    /// UUIDs of assets whose Reimport conversion is still running on the import
    /// worker thread. Once the batch finishes, @ref drawImportPopup calls
    /// @ref applyAssetReload for each entry so the live world/scene picks up the
    /// new asset without the user having to close and reopen the world.
    std::set<kString> reimportReloadPending;
    kShader *getRawShader(const kString &shaderUuid);
    kString getMaterialShaderSource(const nlohmann::json &matJson);
    void applyDefaultMaterialToObject(kObject *obj);
    void reapplyStoredMaterials();

    /**
     * @brief Rebuilds stored-material assignments for every scene in @p w.
     *
     * @ref reapplyStoredMaterials covers the game world; the prefab editor uses a
     * separate kWorld, so this lets the prefab subtree get its assigned .mat
     * materials instead of falling back to the default. Call while the target
     * world's driver is current so any newly created shaders/textures land in
     * the right context.
     *
     * @param w World whose scenes' objects should have their materials rebuilt.
     */
    void reapplyStoredMaterialsInWorld(kWorld *w);
    std::vector<MaterialSnapshot> captureMaterialSubtree(kObject *root);
    void restoreMaterialSubtree(const std::vector<MaterialSnapshot> &snap);
    void assignImportChildUuids(kObject *root);

    // Material drag-preview state
    kObject *matPreviewObject = nullptr;
    std::vector<MaterialSnapshot> matPreviewSnapshot;
    kString matPreviewSourceUuid;

    std::unordered_map<kString, kTexture2D *> textureCache;
    std::unordered_map<kString, kTexture3D *> volumeCache;
    std::unordered_map<kString, kShader *> shaderCache;

    /** @brief Caches prefab root JSON by prefab UUID for efficient dirty checking. */
    std::unordered_map<kString, nlohmann::json> prefabTemplateCache;

    /// @brief Cached .prefab template (uuid + object subtree) keyed by file path.
    ///
    /// The terrain foliage brush spawns many instances of the same prefab in a
    /// single stroke, so the parsed template is kept here rather than re-read
    /// from disk for every instance. Cleared whenever the prefab template cache
    /// is cleared.
    struct FoliagePrefabTemplate
    {
        kString uuid;          ///< Prefab asset UUID (stamped as the instance's prefab_ref).
        nlohmann::json root;   ///< Object subtree template.
    };
    std::unordered_map<kString, FoliagePrefabTemplate> foliagePrefabCache;

    kString dragHoverObjectUuid;

    // --- Physics simulation -------------------------------------------------
    void startPhysicsSimulation();
    void stopPhysicsSimulation();
    void stepPhysics(float dt);

    kPhysicsManager *physicsManager = nullptr;
    std::vector<kObject *> physicsBodies;
    std::vector<kObject *> characterBodies;

    /// Last-frame physics statistics (World panel diagnostics).
    float physicsStepMs = 0.0f;      ///< Wall time spent in the last physics step.
    int physicsAwakeBodies = 0;      ///< Dynamic/kinematic bodies still awake.
    int physicsContactEvents = 0;    ///< Contact events captured by the last step.

    float getPhysicsStepMs() const { return physicsStepMs; }
    int getPhysicsAwakeBodyCount() const { return physicsAwakeBodies; }
    int getPhysicsBodyCount() const { return static_cast<int>(physicsBodies.size()); }
    int getPhysicsContactEventCount() const { return physicsContactEvents; }

    std::map<kString, kNavMesh *> bakedNavMeshes;

    // --- Scripting ----------------------------------------------------------
    void buildScripts(bool logSummary = false);
    void startScripts();
    void stopScripts();
    void pollScriptChanges(float dt);
    float scriptWatchTimer = 0.0f;

    /**
     * @brief Invokes a Button widget's On Click script/logic-graph function.
     *
     * Resolves the target object per @ref GuiWidget::actionTarget:
     *  - Self:       the object owning/displaying the .ui layout (@p uiObjectUuid).
     *  - Children:   the selected descendant, or the first descendant that
     *                defines @ref GuiWidget::actionFunctionName.
     *  - SceneObject: the object recorded in @ref GuiWidget::actionObjectUuid.
     *
     * The function must be a zero-argument top-level function in a script
     * module currently running on the target object (hand-written AngelScript
     * or the generated script of a logic graph).
     *
     * @param widget       Button widget carrying the action descriptor.
     * @param uiObjectUuid UUID of the scene object displaying the .ui layout.
     * @return true when a matching function was found and executed successfully.
     */
    bool invokeGuiButtonAction(const GuiWidget &widget, const kString &uiObjectUuid);

    // Editor path
    fs::path exePath;
    fs::path baseDir;

    /**
     * @brief Identifies the most recently focused editor panel.
     *
     * Persisted across frames by main.cpp and consumed by PanelInspector to
     * decide which selection context to display (project asset, scene object,
     * animator node, shader preview, etc.).
     *
     * @note "Logic" corresponds to the Script Editor panel, which edits .logic
     *       visual-scripting graphs (also the source of generated AngelScript).
     */
    enum class FocusedPanel
    {
        None,        ///< No tracked panel has focus yet.
        Project,     ///< Project asset browser.
        Hierarchy,   ///< Scene-graph tree.
        Scene,       ///< World viewport.
        Logic,       ///< Script Editor (.logic visual scripting).
        Animator,    ///< Animator state-machine editor.
        Particle,    ///< Particle system editor.
        Shader,      ///< Shader node-graph editor.
        Animation,   ///< Cinematic / animation timeline editor.
        Gui,         ///< In-game GUI (PanelGui) editor.
        Prefab,      ///< Prefab editor viewport (isolated prefab world).
    };

    // Editor mode — controls what the World panel renders
    enum class EditorMode
    {
        GameWorld,        ///< Normal scene editing
        PrefabPreview,    ///< Previewing/editing a .prefab asset
        ParticlePreview   ///< Previewing a .particle asset
    };
    EditorMode activeMode = EditorMode::GameWorld;

    // Project info
    kString projectName;
    bool projectOpened = false;
    bool projectSaved = true;

    // Project path
    fs::path projectPath;
    std::vector<kString> currentDir;

    // World info
    kString worldName = "";
    fs::path worldPath;

    PanelProject *panelProject = nullptr;
    PanelHierarchy *panelHierarchy = nullptr;
    PanelLogicGraph *panelLogicGraph = nullptr;
    PanelShaderGraph *panelShaderGraph = nullptr;
    PanelConsole *panelConsole = nullptr;
    PanelGame *panelGame = nullptr;
    PanelTerrain *panelTerrain = nullptr;
    PanelAnimator *panelAnimator = nullptr;
    PanelAnimation *panelAnimation = nullptr;
    PanelParticle  *panelParticle  = nullptr;
    PanelGui       *panelGui       = nullptr;
    PanelLighting  *panelLighting  = nullptr;

    // --- Lighting bake settings / cache ------------------------------------
    LightingBakeSettings lightingSettings;
    std::vector<LightingLightmapCacheEntry> lightingLightmapCache;
    std::vector<LightingLightProbeCacheEntry> lightingLightProbeCache;
    std::vector<LightingReflectionProbeCacheEntry> lightingReflectionProbeCache;
    kString lightingLastBake;
    kString lightingStatus;
    uint64_t lightingCacheBytes = 0;
    int lightingLightmapCount = 0;
    int lightingLightProbeCount = 0;
    int lightingReflectionProbeCount = 0;

    // --- Asynchronous lighting bake ----------------------------------------
    bool lightingBakeActive = false;               ///< Worker bake is in flight.
    bool lightingBakePopupOpened = false;          ///< Progress modal is open.
    float lightingBakeDisplayProgress = 0.0f;      ///< Snapshot of worker progress (main thread).
    kString lightingBakeDisplayStatus;             ///< Snapshot of worker status (main thread).
    std::chrono::steady_clock::time_point lightingBakeStartTime;
    std::unique_ptr<LightingBakeJob> lightingBakeJob; ///< Scene snapshot owned by the worker.
    std::thread lightingBakeThread;                ///< Bake worker thread.
    std::mutex lightingBakeMutex;                  ///< Guards progress/status/result hand-off.
    std::atomic<bool> lightingBakeCancel{false};   ///< Set by the Cancel button / lifecycle.
    std::atomic<bool> lightingBakeDone{false};     ///< Set when the worker finishes.
    LightingBakeResult lightingBakeWorkerResult;   ///< Result produced by the worker.
    float lightingBakeSharedProgress = 0.0f;       ///< Worker-written progress (guarded).
    std::string lightingBakeSharedStatus;          ///< Worker-written status (guarded).

    kTerrainManager *terrainManager = nullptr;
    kCamera *editorCamera = nullptr;
    kCamera *defaultGameCamera = nullptr;

    // Editor-camera orbit state
    kVec3 editorCamOrbitPivot = kVec3(0.0f, 3.5f, 0.0f);
    float editorCamOrbitDistance = 14.0f;
    bool editorCamLoadPending = false;

    // --- Incremental world loading -----------------------------------------
    // A large world is streamed in across frames by updateWorldLoading(). The
    // parsed JSON, the created scenes and the terrain tiles are held here so a
    // load can be paused and resumed between frames without losing progress.
    bool worldLoading = false;              ///< True while a deferred load is active.
    int worldLoadPhase = 0;                 ///< State machine phase (0 = idle).
    float worldLoadProgress = 0.0f;         ///< 0..1 progress for the overlay.
    kString worldLoadStatus;                ///< Human-readable phase description.
    fs::path worldLoadPath;                 ///< File currently being loaded.
    json worldLoadData;                     ///< Parsed .world JSON (owned during load).
    std::thread worldLoadParseThread;       ///< Worker that reads/parses the .world.
    std::mutex worldLoadParseMutex;         ///< Guards worldLoadData / error during parse.
    std::atomic<bool> worldLoadParseDone{false}; ///< Set when the worker finishes.
    kString worldLoadParseError;            ///< Parse error reported by the worker.
    std::vector<kScene *> worldLoadOldScenes;   ///< Previous scenes being torn down.
    std::vector<kScene *> worldLoadScenes;      ///< Newly created scenes, by JSON index.
    std::vector<kTerrain *> worldLoadTerrainTiles; ///< Terrain tiles for the data passes.
    size_t worldLoadOldSceneIndex = 1;      ///< Current old scene during teardown.
    size_t worldLoadSceneIndex = 0;         ///< Current scene during object/material load.
    size_t worldLoadObjectIndex = 0;        ///< Current object within the scene.
    size_t worldLoadTotalObjects = 0;       ///< Object count for the progress bar.
    size_t worldLoadLoadedObjects = 0;      ///< Objects loaded so far.
    size_t worldLoadTileIndex = 0;          ///< Current terrain tile during data passes.
    bool worldLoadPopupOpened = false;      ///< Whether the overlay popup was opened.

    // --- Preview world (for prefab / particle / animator preview) ---
    kWorld *previewWorld = nullptr;    ///< Standalone world for asset preview, separate from the game world.
    kCamera *previewCamera = nullptr;  ///< Camera for the preview world (orbit-style).
    kString previewAssetPath;          ///< Current asset file being previewed.
    kString previewAssetType;          ///< Extension of the previewed asset (".prefab", ".particle").

    // Preview-camera orbit state (reset every time a new asset is opened)
    float previewCamPitch = 24.09f;  ///< Orbit pitch (degrees), matches model viewer default.
    float previewCamYaw   = 26.57f;  ///< Orbit yaw (degrees), matches model viewer default.
    kVec3 previewCamPivot = kVec3(0.0f, 0.0f, 0.0f);  ///< Orbit pivot (AABB centre of previewed asset).
    float previewCamDist  = 5.0f;    ///< Orbit distance, computed via framePreviewCamera().
    bool  previewCamDragging = false; ///< True while the user is dragging to orbit.
    kScene *previewGridScene = nullptr;       ///< Ground-grid scene rendered on top of the preview world.
    kObject *previewParticleObject = nullptr; ///< Preview-scene object owning the live emitters.
    uint64_t previewParticleRevision = 0;     ///< Last synced PanelParticle revision.
    bool previewParticlesReady = false;        ///< True once preview emitters were registered.
    bool particlePreviewActive = false;        ///< True while the Particle Editor preview is live.

    void setEditorMode(EditorMode mode, const kString &assetPath = "", const kString &assetType = "");
    /** @brief Enables/disables the standalone Particle Editor preview (outside the World panel). */
    void setParticlePreviewEnabled(bool enabled);
    void initPreviewWorld();
    void destroyPreviewWorld();
    void framePreviewCamera();
    /** @brief Synchronises and advances the live particle preview (Particle Preview mode). */
    void updateParticlePreview(float deltaTime);
    /** @brief Restarts the preview particle simulation (emitter clocks, pre-warm, bursts). */
    void restartParticlePreview();

    std::vector<ImportTask> importQueue;
    std::future<void> importFuture;
    std::atomic<int> filesProcessed{0};
    std::atomic<bool> batchDone{false};
    std::mutex queueMutex;
    bool showingMessageBox = false;

    bool showImportPopup = false;
    std::chrono::steady_clock::time_point importEndTime;
    std::vector<ImportTask> importTasks;
    std::vector<ThumbnailTask> thumbnailQueue;
    kOffscreenRenderer thumbnailRenderer{128, 128};

    void drawImportPopup(PanelConsole *console);
    void processThumbnailQueue(PanelConsole *console);

    std::unordered_map<kString, FileInfo> fileMap;
    std::unordered_map<kString, kString> uuidMap;

    /// Path-keyed, git-tracked mirror of each asset's identity (UUID/type) and
    /// user-chosen import settings, stored in `Config/import_settings.json`.
    ///
    /// Library/ is a regenerable cache that most projects gitignore, and even
    /// when its Metadata folder is committed it can be wiped by a clean checkout
    /// or orphaned by a regenerated assets.json (which mints new UUIDs). This
    /// store is what keeps import settings — and the UUIDs that every scene
    /// reference depends on — stable when a project travels between machines.
    json importSettingsStore = json::object();
    bool importSettingsStoreLoaded = false;
    bool importSettingsStoreDirty = false;

    /// UUID -> source checksum of imports that failed (an FBX version the importer
    /// cannot read, for instance). Retrying those on every scan would repeat the
    /// same error forever, because their thumbnail is never generated; a source
    /// change or an explicit Reimport clears the entry.
    std::unordered_map<kString, kString> failedImports;
    std::unordered_map<kString, ObjectInfo> objectMap;

    std::vector<kString> selectedObjects;
    void selectObject(const kString uuid, bool clearList = false);
    void deselectObject(const kString uuid);

    kObject *selectedObject = nullptr;
    kScene *selectedScene = nullptr;
    bool worldSelected = false;

    // --- Prefab-panel–specific selection (totally separate from world panel) ---
    std::vector<kString> prefabSelectedObjects;
    kObject *prefabSelectedObject = nullptr;

    /** @brief Returns the selection appropriate for the currently-focused panel. */
    std::vector<kString> &getActiveSelectedObjects()
        { return hierarchyShowsPrefab ? prefabSelectedObjects : selectedObjects; }
    kObject *&getActiveSelectedObject()
        { return hierarchyShowsPrefab ? prefabSelectedObject : selectedObject; }

    ImGuizmo::OPERATION manipulatorType = ImGuizmo::TRANSLATE;
    ImGuizmo::MODE manipulatorMode = ImGuizmo::LOCAL;

    /// On-screen size of the node billboard gizmo icons (light, decal, particle,
    /// camera, audio). Edited from the World viewport "Gizmo Settings" dropdown
    /// and pushed to every renderer (editor, game, prefab). Persisted per-project
    /// (Config/project.json -> "icon_gizmo_size").
    float iconGizmoSize = 0.5f;
    /// Visual radius of the light/reflection probe preview spheres
    /// (Config/project.json -> "probe_gizmo_size"). Independent from the
    /// probe group's influence radius / probe size.
    float probeGizmoSize = 0.5f;

    /// World viewport overlay toggles (Preview Settings dropdown). Both default
    /// to on; they only affect the editor viewport, never the game.
    bool showEditorGrid = true;   ///< Show the editor grid plane.
    bool showEditorGizmo = true;  ///< Show the transform gizmo, probe gizmos and debug overlays.

    /// Grid overlay mesh created by main(); the World panel toggles its
    /// visibility through showEditorGrid.
    kMesh *editorGridMesh = nullptr;

    // Prefab panel has its own ImGuizmo state so it doesn't interfere with the
    // world panel's gizmo mode.
    ImGuizmo::OPERATION prefabManipulatorType = ImGuizmo::TRANSLATE;
    ImGuizmo::MODE prefabManipulatorMode = ImGuizmo::LOCAL;

    /// Tracks which world the hierarchy panel should display.
    /// true = prefab world, false = game world.
    bool hierarchyShowsPrefab = false;

    UndoRedoManager undoRedo;
    PivotMode pivotMode = PivotMode::LastSelected;
    ShaderPreviewState shaderPreview;

    /// Most recently focused editor panel; drives what PanelInspector displays.
    FocusedPanel lastFocusedPanel = FocusedPanel::None;

    /// ImGui window id (see main.cpp's applyPendingFocus) to focus after a
    /// project load. A project load restores the panel that had focus when the
    /// project was saved by setting this; main.cpp re-asserts the focus on every
    /// frame while restoreFocusFrames > 0 (panels are created in draw order, so
    /// a window drawn *after* the target — e.g. the IngameUI editor — would
    /// otherwise become the active dock tab and steal the restored focus).
    /// Kept separate from mainmenu.h's global `pendingFocusWindow`, which is
    /// cleared while restoring the workspace layout and must not cancel the
    /// restored-panel focus.
    kString restoreFocusWindow;

    /// Frames left to re-assert restoreFocusWindow. Armed by
    /// loadEditorFocusSettings() and re-armed by main.cpp when the deferred
    /// workspace layout is finally applied; main.cpp counts it down. Zero means
    /// "stop requesting focus" — the window id is kept so a layout reload on a
    /// later frame can re-arm it.
    int restoreFocusFrames = 0;

    /// @brief (Re)starts the countdown that keeps re-focusing the saved panel.
    ///
    /// Called when the saved project is loaded and again right after its
    /// workspace layout has been applied, so the focus survives the layout
    /// (dock node tab selection) and any panel opened later in the same frame.
    /// Does nothing (and disarms) when no window was restored.
    void armEditorFocusRestore(int frames = 6);

    /// Restores lastFocusedPanel (and queues the matching window focus) from the
    /// saved Config/project.json. Called after a project is opened/loaded.
    void loadEditorFocusSettings();

private:
    kWindow *window;
    kWorld *world;
    kRenderer *renderer;
    kGuiManager *gui = nullptr;
    kScene *scene = nullptr;
    kString initialWindowTitle;

    // --- Runtime UI text / typewriter state -------------------------------
    struct UiWidgetRuntimeState
    {
        bool        hasTextOverride = false;
        std::string textOverride;
        bool        typewriterPlaying = false;
        float       typewriterElapsed = 0.0f;
        std::string typewriterSource;
    };
    // UI object UUID -> widget id -> runtime state.
    std::unordered_map<kString, std::unordered_map<int, UiWidgetRuntimeState>> uiRuntimeWidgets;

    // --- Lighting cache persistence ---------------------------------------
    void loadLightingCache();
    void saveLightingCache();
    kString lightingSettingsProject;
    kString lightingCacheProject;
    bool lightingSettingsLoaded = false;
    bool lightingCacheLoaded = false;

    /** @brief Applies a completed bake result, refreshes textures/cache/UI. */
    void finishLightingBake(LightingBakeResult &result,
                            std::chrono::steady_clock::time_point startTime);
    /** @brief Cancels and joins an active bake before scene objects are destroyed. */
    void cancelLightingBakeAndWait();
    /**
     * @brief Effective linear diffuse albedo of a material for GI bounces.
     *
     * Multiplies the material diffuse colour by the average colour of its
     * albedo/diffuse texture (decoded from sRGB to linear) when the texture
     * pixels are available in the project. Falls back to the flat material
     * colour for untextured materials.
     */
    kVec3 resolveMaterialAlbedo(kMaterial *material);
    /** @brief Effective linear emissive radiance of a material (colour + emissive map average). */
    kVec3 resolveMaterialEmissive(kMaterial *material);
    /** @brief Averages a project texture's pixels in linear space. */
    bool sampleMaterialTextureAverage(kTexture *texture, kVec3 &outAverage);

    kString checkAssetType(const fs::path &p);
    void startBatchImport(const std::vector<ImportTask> &tasks);

    // --- Git-tracked import settings store (Config/import_settings.json) -----
    //
    // The store is keyed by the asset's path relative to Assets/ so it does not
    // depend on the volatile UUID, and it is committed with the project so a
    // fresh clone on another machine restores both the UUIDs and the import
    // settings without relying on the Library cache.

    /// @brief Absolute path of the settings store for the open project.
    fs::path importSettingsStorePath() const;
    /// @brief Loads (or reloads) the settings store from disk for the open project.
    void loadImportSettingsStore();
    /// @brief Writes the settings store back to disk.
    void saveImportSettingsStore();
    /// @brief Finds the store entry for @p relativePath (relative to Assets/), or nullptr.
    json *findStoredImportSettings(const kString &relativePath);
    /// @brief Returns (creating if needed) the store entry for @p relativePath.
    json &upsertStoredImportSettings(const kString &relativePath);
    /// @brief Path of @p assetPath relative to the project's Assets/ folder.
    kString relativeAssetPath(const fs::path &assetPath) const;

    /// @brief Resolved import settings for an asset: Library metadata first, with
    ///        the git-tracked store filling in anything the cache lost.
    json assetSettingsFor(const kString &uuid, const fs::path &srcPath);

    /// @brief Moves a store entry when an asset is renamed so its UUID and
    ///        settings follow the file to its new path.
    void remapImportSettingsStorePath(const fs::path &oldPath, const fs::path &newPath);

    /**
     * @brief Resolves an audio asset UUID to a playable filesystem path.
     *
     * Search order:
     *   1. Converted copy in Library/ImportedAssets (any supported extension).
     *   2. Live asset registry (assets.json) -> Assets/<relative path>.
     *   3. Stale-UUID recovery via Library/Metadata/<uuid>.json, which records
     *      the original source location even after an asset has been re-imported
     *      with a new UUID.  This keeps audio working in freshly cloned projects
     *      where Library/ImportedAssets is never committed to git.
     *
     * @param audioUuid  The kAudioSource::audioFile UUID to resolve.
     * @return           Absolute-ish path (relative to projectPath) if found,
     *                   otherwise an empty path.
     */
    fs::path resolveAudioFileByUuid(const kString &audioUuid);
};

#endif // FILEMANAGER_H
