#include "panel_game.h"
#include "panel_animation.h"
#include "kemena/kscriptbindings.h"
#include <algorithm>
#include <cstdio>

// Van der Corput / Halton sequence used for TAA sub-pixel jitter.
static float haltonSequence(int index, int base)
{
    float result = 0.0f;
    float f = 1.0f;
    while (index > 0)
    {
        f /= (float)base;
        result += f * (float)(index % base);
        index /= base;
    }
    return result;
}

PanelGame::PanelGame(kGuiManager *setGui, Manager *setManager)
    : gui(setGui), manager(setManager)
{
    // Load the transport-control icons (white glyphs on transparent PNGs) from
    // the embedded resources. Textures are cached by the asset manager, so the
    // texture IDs stay valid for the lifetime of the app.
    kAssetManager *am = manager->getAssetManager();
    if (am)
    {
        kTexture2D *texPlay = am->loadTexture2DFromResource("ICON_PLAY_BUTTON", "icon", kTextureFormat::TEX_FORMAT_RGBA);
        if (texPlay)
            iconPlay = texPlay->getTextureID();

        kTexture2D *texPause = am->loadTexture2DFromResource("ICON_PAUSE_BUTTON", "icon", kTextureFormat::TEX_FORMAT_RGBA);
        if (texPause)
            iconPause = texPause->getTextureID();

        kTexture2D *texStop = am->loadTexture2DFromResource("ICON_STOP_BUTTON", "icon", kTextureFormat::TEX_FORMAT_RGBA);
        if (texStop)
            iconStop = texStop->getTextureID();
    }
}

PanelGame::~PanelGame()
{
    // The game view renderer is owned by Manager::gameRenderer and outlives this
    // panel, so it must not be deleted here.
}

// ---------------------------------------------------------------------------
// Camera helpers
// ---------------------------------------------------------------------------

kCamera *PanelGame::findGameCamera() const
{
    kWorld *world = manager->getWorld();
    if (!world)
        return nullptr;

    // Cinematic playback can temporarily take over the rendered camera.
    kCinematicStatus cine;
    getCinematicStatus(cine);
    if (cine.cameraActive && !cine.cameraUuid.empty())
    {
        for (kCamera *cam : world->getCameras())
            if (cam && cam->getUuid() == cine.cameraUuid)
                return cam;
    }
    return findBaseGameCamera();
}

kCamera *PanelGame::findBaseGameCamera() const
{
    kWorld *world = manager->getWorld();
    if (!world)
        return nullptr;

    const auto &cams = world->getCameras();

    // Prefer the explicitly-set default — but verify it is still registered in
    // the world and is not the editor camera (handles deletion and edge cases).
    if (manager->defaultGameCamera &&
        manager->defaultGameCamera != manager->editorCamera &&
        std::find(cams.begin(), cams.end(), manager->defaultGameCamera) != cams.end())
    {
        return manager->defaultGameCamera;
    }

    // Fall back to the first non-editor camera registered in the world.
    for (kCamera *cam : cams)
    {
        if (cam != manager->editorCamera)
            return cam;
    }
    return nullptr;
}

kScene *PanelGame::resolveGameScene(kCamera *camera) const
{
    if (!camera)
        return nullptr;

    kWorld *world = manager->getWorld();
    if (world && !camera->getSceneUuid().empty())
    {
        for (kScene *s : world->getScenes())
        {
            if (s && s->getUuid() == camera->getSceneUuid())
                return s;
        }
    }

    // No explicit assignment (or it no longer exists) — use the active scene.
    return manager->getScene();
}

void PanelGame::renderGame(int viewportW, int viewportH, float dt)
{
    kRenderer *renderer = manager->gameRenderer;
    kWorld    *world    = manager->getWorld();
    if (!renderer || !world || viewportW <= 0 || viewportH <= 0)
        return;

    // Tell the cinematic player which camera is the game camera so "blend"
    // start transitions begin from the Game view's current pose.
    setCinematicGameCamera(findBaseGameCamera());

    kCamera *gameCamera = findGameCamera();
    kScene  *gameScene  = resolveGameScene(gameCamera);
    if (!gameCamera || !gameScene)
        return;

    // Mirror the editor's per-frame sync so the game view honours the same
    // shadow toggle/bias/resolution authored in the scene.
    renderer->setEnableShadow(gameScene->getShadowsEnabled());
    renderer->setShadowBias(gameScene->getShadowBias());
    renderer->setShadowNormalBias(gameScene->getShadowNormalBias());
    renderer->setShadowNormalOffset(gameScene->getShadowNormalOffset());
    renderer->setShadowSoftness(gameScene->getShadowSoftness());
    if (renderer->getShadowResolution() != gameScene->getShadowMapResolution())
        renderer->setShadowResolution(gameScene->getShadowMapResolution());

    // Keep the node gizmo icon size in sync with the editor setting.
    renderer->setIconGizmoSize(manager->iconGizmoSize);
    renderer->setProbeGizmoSize(manager->probeGizmoSize);

    // Keep the camera aspect ratio in sync with the viewport.
    gameCamera->setAspectRatio((float)viewportW / (float)viewportH);

    // kRenderer always draws world->getMainCamera(), so temporarily promote the
    // game camera to main for this pass and restore the editor camera afterwards
    // (the World panel already rendered from it earlier in the frame).
    kCamera *savedCamera = world->getMainCamera();
    world->setMainCamera(gameCamera);

    // Editor billboard gizmo icons (light / camera / decal / audio) are
    // authoring aids only — suppress them for this game/preview pass so they
    // never show up in the Game panel, then restore the editor's setting.
    const bool savedEditorGizmos = renderer->getEditorGizmosEnabled();
    renderer->setEditorGizmosEnabled(false);

    // Screen-space effects belong to the camera: copy this camera's settings onto
    // the Game renderer and only enable the post pass when something is ticked.
    {
        const kCamera::kScreenEffects fx = gameCamera->getScreenEffects();
        kRenderer::kScreenPostSettings post;
        post.hdr = fx.hdr;
        post.exposure = fx.exposure;
        post.ssao = fx.ssao;
        post.ssaoRadius = fx.ssaoRadius;
        post.ssaoIntensity = fx.ssaoIntensity;
        post.ssr = fx.ssr;
        post.ssrPlanarReflection = fx.ssrPlanarReflection;
        post.ssrMaxDistance = fx.ssrMaxDistance;
        post.ssrSteps = fx.ssrSteps;
        post.ssgi = fx.ssgi;
        post.ssgiRadius = fx.ssgiRadius;
        post.ssgiIntensity = fx.ssgiIntensity;
        post.ssaoResolution = fx.ssaoResolution;
        post.ssaoBlur = fx.ssaoBlur;
        post.ssgiResolution = fx.ssgiResolution;
        post.ssgiBlur = fx.ssgiBlur;
        post.ssgiRays = fx.ssgiRays;
        post.ssgiSteps = fx.ssgiSteps;
        post.ssrResolution = fx.ssrResolution;
        post.ssrBlur = fx.ssrBlur;
        post.ssrIntensity = fx.ssrIntensity;
        post.ssrThickness = fx.ssrThickness;
        post.ssrEdgeFade = fx.ssrEdgeFade;
        post.contactShadows = fx.contactShadows;
        post.contactShadowDistance = fx.contactShadowDistance;
        post.contactShadowIntensity = fx.contactShadowIntensity;
        post.contactShadowThickness = fx.contactShadowThickness;
        post.contactShadowSteps = fx.contactShadowSteps;
        post.bloom = fx.bloom;
        post.bloomThreshold = fx.bloomThreshold;
        post.bloomIntensity = fx.bloomIntensity;
        post.bloomRadius = fx.bloomRadius;
        post.bloomResolution = fx.bloomResolution;
        post.lensFlare = fx.lensFlare;
        post.lensFlareIntensity = fx.lensFlareIntensity;
        post.lensFlareGhosts = fx.lensFlareGhosts;
        post.lensFlareSpread = fx.lensFlareSpread;
        post.lensDirt = fx.lensDirt;
        post.lensDirtIntensity = fx.lensDirtIntensity;
        post.lensDirtScale = fx.lensDirtScale;
        post.waterDrops = fx.waterDrops;
        post.waterDropIntensity = fx.waterDropIntensity;
        post.waterDropDensity = fx.waterDropDensity;
        post.waterDropSpeed = fx.waterDropSpeed;
        post.waterRain = fx.waterRain;
        post.depthOfField = fx.depthOfField;
        post.dofFocusDistance = fx.dofFocusDistance;
        post.dofFocusRange = fx.dofFocusRange;
        post.dofIntensity = fx.dofIntensity;
        post.dofSamples = fx.dofSamples;
        post.motionBlur = fx.motionBlur;
        post.motionBlurStrength = fx.motionBlurStrength;
        post.motionBlurSamples = fx.motionBlurSamples;
        post.fogScattering = fx.fogScattering;
        post.fogDensity = fx.fogDensity;
        post.fogStart = fx.fogStart;
        post.fogIntensity = fx.fogIntensity;
        post.fogAnisotropy = fx.fogAnisotropy;
        post.fogSunStrength = fx.fogSunStrength;
        post.fogColor = kVec3(fx.fogColorR, fx.fogColorG, fx.fogColorB);
        post.refraction = fx.refraction;
        post.refractionStrength = fx.refractionStrength;
        post.refractionScale = fx.refractionScale;
        post.refractionSpeed = fx.refractionSpeed;
        post.subsurface = fx.subsurface;
        post.sssStrength = fx.sssStrength;
        post.sssRadius = fx.sssRadius;
        post.sssSamples = fx.sssSamples;
        post.sssColor = kVec3(fx.sssColorR, fx.sssColorG, fx.sssColorB);
        post.vignette = fx.vignette;
        post.vignetteStrength = fx.vignetteStrength;
        post.vignetteRadius = fx.vignetteRadius;
        post.vignetteSoftness = fx.vignetteSoftness;
        post.fisheye = fx.fisheye;
        post.fisheyeStrength = fx.fisheyeStrength;
        post.fxaa = fx.fxaa;
        post.taa = fx.taa;
        post.taaBlend = fx.taaBlend;
        post.chromaticAberration = fx.chromaticAberration;
        post.chromaticAberrationIntensity = fx.chromaticAberrationIntensity;
        post.filmGrain = fx.filmGrain;
        post.filmGrainIntensity = fx.filmGrainIntensity;
        post.filmGrainSize = fx.filmGrainSize;
        post.filmGrainSpeed = fx.filmGrainSpeed;
        post.godRays = fx.godRays;
        post.godRayIntensity = fx.godRayIntensity;
        post.godRayThreshold = fx.godRayThreshold;
        post.godRayDecay = fx.godRayDecay;
        post.godRaySamples = fx.godRaySamples;
        post.godRayResolution = fx.godRayResolution;
        post.autoExposure = fx.autoExposure;
        post.autoExposureKey = fx.autoExposureKey;
        post.autoExposureMin = fx.autoExposureMin;
        post.autoExposureMax = fx.autoExposureMax;
        post.autoExposureSpeed = fx.autoExposureSpeed;
        post.toneMap = fx.toneMap;
        post.toneMapBrightness = fx.toneMapBrightness;
        post.toneMapContrast = fx.toneMapContrast;
        post.toneMapSaturation = fx.toneMapSaturation;
        post.toneMapHue = fx.toneMapHue;
        post.toneMapGamma = fx.toneMapGamma;
        post.toneMapBlack = fx.toneMapBlack;
        post.toneMapWhite = fx.toneMapWhite;
        post.toneMapColorR = fx.toneMapColorR;
        post.toneMapColorG = fx.toneMapColorG;
        post.toneMapColorB = fx.toneMapColorB;
        renderer->setScreenPostSettings(post);

        // TAA renders the scene with a sub-pixel projection offset each frame.
        // The offset is removed again after the post pass so other consumers
        // of the camera projection (picking, future passes) see the clean move.
        if (post.taa)
        {
            ++taaJitterFrame;
            const int jitterIndex = (int)((taaJitterFrame - 1u) % 16u) + 1;
            const float jx = haltonSequence(jitterIndex, 2) - 0.5f;
            const float jy = haltonSequence(jitterIndex, 3) - 0.5f;
            gameCamera->setProjectionJitter(
                kVec2(2.0f * jx / (float)viewportW,
                      2.0f * jy / (float)viewportH));
        }
        else
        {
            taaJitterFrame = 0;
            gameCamera->setProjectionJitter(kVec2(0.0f, 0.0f));
        }

        // The cinematic player's fade overlay also needs the post pass even when
        // the camera has no screen-space effects enabled.
        kCinematicStatus cine;
        getCinematicStatus(cine);
        renderer->setScreenPostShader(
            (post.anyEnabled() || cine.fadeAlpha > 0.0001f)
                ? manager->getScreenPostShader() : nullptr);
        renderer->setScreenFade(cine.fadeAlpha, cine.fadeColor);
    }

    // render() is called with autoClearSwapWindow=false (as the other panels do),
    // so the screen-buffer FBO must be cleared explicitly before drawing.
    renderer->clear();
    renderer->render(world, gameScene, 0, 0, viewportW, viewportH, dt, false);
    // Screen-space post effects for the Game view, gated by the camera above.
    renderer->renderScreenPost();
    gameCamera->setProjectionJitter(kVec2(0.0f, 0.0f));

    renderer->setEditorGizmosEnabled(savedEditorGizmos);
    world->setMainCamera(savedCamera);
}

// ---------------------------------------------------------------------------
// Simulation deltaTime
// ---------------------------------------------------------------------------

float PanelGame::getEffectiveDeltaTime(float dt) const
{
    return (playState == GamePlayState::Paused) ? 0.0f : dt;
}

// ---------------------------------------------------------------------------
// Scene snapshot helpers
// ---------------------------------------------------------------------------

namespace SceneStateSnapshot
{
    // Recursive worker for capture(): records a node and its descendants.
    // The live pointer + parent edge let a node that was destroyed (detached
    // from the graph) be re-attached on restore; the engine retains the memory
    // of runtime-destroyed objects, so the pointer stays valid afterwards.
    static void captureNodeRecursive(kObject *node, std::vector<ObjectTransformSnapshot> &out)
    {
        if (!node)
            return;
        ObjectTransformSnapshot snap;
        snap.uuid   = node->getUuid();
        snap.object = node;
        snap.parent = node->getParent();
        snap.pos    = node->getPosition();
        snap.rot    = node->getRotation();
        snap.scale  = node->getScale();
        snap.active = node->getActive();
        snap.state  = node->serialize();   // Full JSON snapshot for non-transform revert
        out.push_back(snap);
        for (kObject *child : node->getChildren())
            captureNodeRecursive(child, out);
    }

    void capture(Manager *manager, std::vector<ObjectTransformSnapshot> &out)
    {
        out.clear();
        if (!manager)
            return;
        kScene *scene = manager->getScene();
        if (scene)
            captureNodeRecursive(scene->getRootNode(), out);
    }

    void restore(Manager *manager, std::vector<ObjectTransformSnapshot> &snapshots)
    {
        if (!manager)
        {
            snapshots.clear();
            return;
        }

        // Tracks whether any node had to be put back on the graph so the
        // hierarchy can be rebuilt once at the end.
        bool revivedAny = false;

        for (const auto &snap : snapshots)
    {
        // Prefer the live pointer captured at Play. A node destroyed during
        // play is only detached from the scene graph (its memory is retained),
        // so findObjectByUuid() cannot locate it — it walks the graph only.
        kObject *obj = snap.object;
        if (!obj)
            obj = manager->findObjectByUuid(snap.uuid);
        if (!obj)
            continue;

        // Revive nodes that were destroyed during play: a live node with no
        // parent was detached by destroyObject(). Re-attach it under the parent
        // it had at capture time. The snapshot is captured in pre-order (a
        // parent before its descendants), so a destroyed parent is already back
        // on the graph by the time its children are processed here.
        if (obj->getParent() == nullptr && snap.parent != nullptr)
        {
            obj->setParent(snap.parent);
            revivedAny = true;
        }

        // Restore transform and active state. A GameObject destroyed by a script
        // during play is hidden + flagged; clearing the flag below brings it back.
        obj->setPosition(snap.pos);
        obj->setRotation(snap.rot);
        obj->setScale(snap.scale);
        obj->setActive(snap.active);
        obj->setDestroyed(false);

        // Restore non-transform properties from the full JSON snapshot.
        const auto &j = snap.state;
        if (j.is_null() || !j.is_object())
            continue;

        // --- Common properties ---
        if (j.contains("name") && j["name"].is_string())
            obj->setName(kString(j["name"].get<std::string>()));
        if (j.contains("static") && j["static"].is_boolean())
            obj->setStatic(j["static"].get<bool>());

        // --- Camera-specific ---
        if (j.contains("fov") && j["fov"].is_number())
        {
            kCamera *cam = dynamic_cast<kCamera *>(obj);
            if (cam)
            {
                cam->setFOV(j["fov"].get<float>());
                if (j.contains("near_clip")    && j["near_clip"].is_number())    cam->setNearClip(j["near_clip"].get<float>());
                if (j.contains("far_clip")     && j["far_clip"].is_number())     cam->setFarClip(j["far_clip"].get<float>());
                if (j.contains("scene_uuid")   && j["scene_uuid"].is_string())   cam->setSceneUuid(j["scene_uuid"].get<std::string>());
                if (j.contains("aspect_ratio") && j["aspect_ratio"].is_number()) cam->setAspectRatio(j["aspect_ratio"].get<float>());
            }
        }

        // --- Light-specific ---
        if ((j.contains("power") && j["power"].is_number()) || j.contains("light_type"))
        {
            kLight *light = dynamic_cast<kLight *>(obj);
            if (light)
            {
                if (j.contains("power")    && j["power"].is_number())    light->setPower(j["power"].get<float>());
                if (j.contains("diffuse")  && j["diffuse"].is_object())
                {
                    const auto &d = j["diffuse"];
                    if (d.contains("x") && d["x"].is_number() &&
                        d.contains("y") && d["y"].is_number() &&
                        d.contains("z") && d["z"].is_number())
                        light->setDiffuseColor(kVec3(d["x"].get<float>(), d["y"].get<float>(), d["z"].get<float>()));
                }
                if (j.contains("specular") && j["specular"].is_object())
                {
                    const auto &s = j["specular"];
                    if (s.contains("x") && s["x"].is_number() &&
                        s.contains("y") && s["y"].is_number() &&
                        s.contains("z") && s["z"].is_number())
                        light->setSpecularColor(kVec3(s["x"].get<float>(), s["y"].get<float>(), s["z"].get<float>()));
                }
                if (j.contains("constant")     && j["constant"].is_number())     light->setConstant(j["constant"].get<float>());
                if (j.contains("linear")       && j["linear"].is_number())       light->setLinear(j["linear"].get<float>());
                if (j.contains("quadratic")    && j["quadratic"].is_number())    light->setQuadratic(j["quadratic"].get<float>());
                if (j.contains("cutoff")       && j["cutoff"].is_number())       light->setCutOff(j["cutoff"].get<float>());
                if (j.contains("outer_cutoff") && j["outer_cutoff"].is_number()) light->setOuterCutOff(j["outer_cutoff"].get<float>());
            }
        }

        // --- Mesh-specific ---
        if (j.contains("cast_shadow") && j["cast_shadow"].is_boolean())
        {
            kMesh *mesh = dynamic_cast<kMesh *>(obj);
            if (mesh)
            {
                mesh->setCastShadow(j["cast_shadow"].get<bool>());
                if (j.contains("receive_shadow") && j["receive_shadow"].is_boolean())
                    mesh->setReceiveShadow(j["receive_shadow"].get<bool>());
            }
        }
        }

        // If anything was revived, the hierarchy tree no longer matches the
        // scene graph — rebuild it so the restored objects reappear in the
        // editor.
        if (revivedAny && manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        snapshots.clear();
    }
}

void PanelGame::captureSnapshot()
{
    SceneStateSnapshot::capture(manager, sceneSnapshot);
}

void PanelGame::restoreSnapshot()
{
    SceneStateSnapshot::restore(manager, sceneSnapshot);
}

// ---------------------------------------------------------------------------
// Play state transitions
// ---------------------------------------------------------------------------

void PanelGame::pressPlay()
{
    // Isolated cinematic editing and game playback are mutually exclusive. If a
    // cinematic edit session is still active, restore its scene snapshot and
    // clear the flag before the game captures its own snapshot below.
    if (manager && manager->panelAnimation)
        manager->panelAnimation->setCinematicEditing(false);

    // Entering Play mode must return the editor to the GameWorld view when it
    // is in a particle/animator preview. Otherwise main.cpp's game logic gate
    // would skip stepAnimators()/physics/scripts even though the Game panel is
    // rendering the game world — making the animator appear frozen. This also
    // covers resuming from Pause after the user opened a preview asset.
    // PrefabPreview is intentionally left alone: it renders through its own
    // world and already lets the game logic keep running.
    if (manager->activeMode != Manager::EditorMode::GameWorld &&
        manager->activeMode != Manager::EditorMode::PrefabPreview)
        manager->setEditorMode(Manager::EditorMode::GameWorld);

    if (playState == GamePlayState::Stopped)
    {
        kWorld *world = manager->getWorld();

        // Clear defaultGameCamera if it is the editor camera or has been deleted
        // from the world (stale pointer), so the auto-pick below can refresh it.
        if (manager->defaultGameCamera && world)
        {
            const auto &cams = world->getCameras();
            bool isEditorCam = (manager->defaultGameCamera == manager->editorCamera);
            bool isStale = (std::find(cams.begin(), cams.end(),
                                      manager->defaultGameCamera) == cams.end());
            if (isEditorCam || isStale)
                manager->defaultGameCamera = nullptr;
        }

        // Auto-pick the first non-editor camera as default if none is set.
        if (!manager->defaultGameCamera && world)
        {
            for (kCamera *cam : world->getCameras())
            {
                if (cam != manager->editorCamera)
                {
                    manager->defaultGameCamera = cam;
                    break;
                }
            }
        }

        // The cinematic player blends from this camera; script playback starts
        // before the Game panel renders its first frame, so register it now.
        setCinematicGameCamera(manager->defaultGameCamera);

        // Remember whether the project was already dirty before entering play.
        // Scene edits made while playing are temporary (restored on Stop) and
        // must not leave the project flagged as unsaved.
        projectSavedBeforePlay = manager->projectSaved;

        captureSnapshot();
        // Spawn physics bodies for every object that opted in. Must happen
        // AFTER captureSnapshot so the snapshot records the editor-authored
        // transforms (not whatever physics moves them to during update).
        manager->startPhysicsSimulation();
        // Start audio and animators before scripts so Awake()/Start() can
        // already drive sound playback and animation state.
        manager->startGameAudio();
        manager->startAnimators();
        // Particle emitters (descriptors live on scene objects).
        world->startParticles();
        // Compile attached scripts to bytecode and dispatch Awake()/Start().
        manager->startScripts();
        playState = GamePlayState::Playing;
    }
    else if (playState == GamePlayState::Paused)
    {
        // Resume all in-game audio clips that were paused by pressPause().
        manager->resumeGameAudio();
        playState = GamePlayState::Playing;
    }
}

void PanelGame::pressPause()
{
    if (playState == GamePlayState::Playing)
    {
        // Freeze in-game audio in sync with the paused simulation.
        manager->pauseGameAudio();
        playState = GamePlayState::Paused;
    }
}

void PanelGame::pressStop()
{
    if (playState != GamePlayState::Stopped)
    {
        // Stop all in-game audio before tearing down the scene state.
        manager->stopGameAudio();
        // Tear down physics BEFORE restoring transforms so the bodies don't
        // overwrite our restored positions on a final sync.
        manager->stopPhysicsSimulation();
        // Dispatch OnDestroy() and release every script instance.
        manager->stopScripts();
        // Tear down animator controllers and restore the bind pose.
        manager->stopAnimators();
        // Stop emitters before the scene snapshot is restored.
        if (kWorld *w = manager->getWorld())
            w->stopParticles();
        restoreSnapshot();

        // Restore the dirty flag captured before Play. Any scene edits made
        // during play were rolled back by the snapshot above, so they must not
        // keep the project marked as unsaved.
        playState = GamePlayState::Stopped;
        manager->projectSaved = projectSavedBeforePlay;
        manager->refreshWindowTitle();
    }
}

// ---------------------------------------------------------------------------
// draw
// ---------------------------------------------------------------------------

void PanelGame::draw(bool &isOpened)
{
    if (!isOpened)
    {
        // Never report a hidden panel as focused/hovered: the main loop reads
        // these to pick the active Hierarchy context.
        hovered = false;
        focused = false;
        return;
    }

    bool enabled = manager->projectOpened;
    bool isStopped = (playState == GamePlayState::Stopped);
    bool isPlaying = (playState == GamePlayState::Playing);
    bool isPaused = (playState == GamePlayState::Paused);

    gui->beginDisabled(!enabled);
    // Disable keyboard/gamepad navigation inside the game panel so the arrow
    // keys (and Tab) never move focus between the Play/Pause/Stop buttons.
    gui->windowStart("Game", &isOpened, ImGuiWindowFlags_NoNavInputs);

    // Publish focus/hover so the main loop can treat the Game panel like the
    // World panel for the active Hierarchy context (see main.cpp).
    hovered = gui->isWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
    focused = gui->isWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    // ---- Toolbar: status (right) + transport buttons (centred) -------------
    // While the game is playing, sample a live FPS readout (frames counted over
    // a rolling half-second window) that is shown in the status label.
    if (isPlaying)
    {
        fpsElapsed += gui->getDeltaTime();
        ++fpsFrames;
        if (fpsElapsed >= 0.5f)
        {
            currentFps = (fpsFrames > 0) ? (float)fpsFrames / fpsElapsed : 0.0f;
            fpsElapsed = 0.0f;
            fpsFrames = 0;
        }
    }

    // Status string — "Playing" carries the measured frame rate. Before the
    // first rolling sample completes, fall back to the instantaneous rate so
    // the label never flashes "Playing (0 fps)" at startup.
    char statusText[64];
    if (isPlaying)
    {
        float fpsVal = currentFps;
        if (fpsVal <= 0.0f)
        {
            float dt = gui->getDeltaTime();
            if (dt > 0.0001f)
                fpsVal = 1.0f / dt;
        }
        snprintf(statusText, sizeof(statusText), "Playing (%.0f fps)", fpsVal);
    }
    else if (isPaused)
        snprintf(statusText, sizeof(statusText), "Paused");
    else
        snprintf(statusText, sizeof(statusText), "Stopped");

    // Full toolbar width, measured before any widget is placed on this row.
    const float rowW    = gui->getContentRegionAvail().x;
    const float statusW = gui->calcTextSize(statusText).x;

    // Square icon buttons (uniform frame padding so width == height).
    gui->pushStyleVar(ImGuiStyleVar_ItemSpacing, kVec2(2, 0));
    gui->pushStyleVar(ImGuiStyleVar_FramePadding, kVec2(3, 3));

    // Transport geometry.
    const float iconSize = 24.0f;          // Icon glyph size inside each button.
    const float btnW     = iconSize + 6.0f; // Button width  = icon + 2 * FramePadding.x (3 px).
    const float btnH     = iconSize + 6.0f; // Button height = icon + 2 * FramePadding.y (3 px).
    const float btnGap   = 6.0f;           // Horizontal gap between the buttons.
    const float buttonsW = btnW * 3.0f + btnGap * 2.0f;

    // The three buttons stay centred; they are only pushed left when they would
    // otherwise collide with the right-aligned status label on narrow panels.
    const float statusStartX   = rowW - statusW;        // Right-aligned status.
    const float maxButtonsEndX = statusStartX - 12.0f;  // 12 px clearance from the status.
    float centredX = (rowW - buttonsW) * 0.5f;
    if (centredX + buttonsW > maxButtonsEndX)
        centredX = maxButtonsEndX - buttonsW;
    if (centredX < 0.0f)
        centredX = 0.0f;

    // The status text is shorter than the icon buttons, so nudge it down so
    // both share the same vertical centre line.
    const float rowTopY     = gui->getCursorPosY();
    const float textH       = gui->calcTextSize(statusText).y;
    const float textOffsetY = (btnH > textH) ? (btnH - textH) * 0.5f : 0.0f;

    // Status text, right-aligned & vertically centred on the toolbar.
    gui->setCursorPos(kVec2(statusStartX, rowTopY + textOffsetY));
    if (isPlaying)
        gui->textColored(kVec4(0.35f, 0.90f, 0.35f, 1.0f), statusText);
    else if (isPaused)
        gui->textColored(kVec4(1.00f, 0.80f, 0.20f, 1.0f), statusText);
    else
        gui->textDisabled(statusText);

    // ---- Aspect-ratio preset (left-aligned on the transport row) -----------
    // Height-matched to the transport buttons and vertically centred on the same
    // row, with a small left margin so it doesn't hug the panel edge.
    {
        const float aspectPadY = ImMax(0.0f, (btnH - gui->getFontSize()) * 0.5f);
        gui->pushStyleVar(ImGuiStyleVar_FramePadding, kVec2(8.0f, aspectPadY));
        gui->setCursorPos(kVec2(8.0f, rowTopY)); // 8 px left margin, same row top

        static const char *kAspectNames[] = { "Free Aspect", "3:2", "4:3", "5:4", "16:9", "16:10", "Custom" };
        int aspectIdx = (int)aspectRatio;
        gui->setNextItemWidth(140.0f);
        if (ImGui::Combo("##gameAspect", &aspectIdx, kAspectNames, IM_ARRAYSIZE(kAspectNames)))
            aspectRatio = (GameAspectRatio)aspectIdx;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Game viewport aspect ratio");

        if (aspectRatio == GameAspectRatio::Custom)
        {
            gui->sameLine(0.0f, 4.0f);
            gui->setNextItemWidth(84.0f);
            ImGui::DragFloat("##gameAspectW", &customAspectW, 0.1f, 0.1f, 100.0f, "W %.1f");
            gui->sameLine(0.0f, 4.0f);
            gui->setNextItemWidth(84.0f);
            ImGui::DragFloat("##gameAspectH", &customAspectH, 0.1f, 0.1f, 100.0f, "H %.1f");
        }
        gui->popStyleVar();
    }

    // Place the centred transport buttons at the row top.
    gui->setCursorPos(kVec2(centredX, rowTopY));

    // ---- Play button (icon) ------------------------------------------------
    if (isPlaying)
    {
        gui->pushStyleColor(ImGuiCol_Button, kVec4(0.26f, 0.59f, 0.98f, 1.00f));
        gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.26f, 0.59f, 0.98f, 0.85f));
    }
    if (gui->imageButton("GamePlay", iconPlay, kVec2(iconSize, iconSize)) && !isPlaying)
        pressPlay();
    if (isPlaying)
        gui->popStyleColor(2);
    if (gui->isItemHovered())
        gui->setItemTooltip(isPaused ? "Resume" : "Play");

    gui->sameLine(0.0f, btnGap);

    // ---- Pause button (icon) -----------------------------------------------
    if (isPaused)
    {
        gui->pushStyleColor(ImGuiCol_Button, kVec4(0.85f, 0.65f, 0.10f, 1.00f));
        gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.95f, 0.75f, 0.20f, 1.00f));
    }
    gui->beginDisabled(isStopped);
    if (gui->imageButton("GamePause", iconPause, kVec2(iconSize, iconSize)))
    {
        if (isPlaying)
            pressPause();
        else if (isPaused)
            pressPlay(); // resume
    }
    gui->endDisabled();
    if (isPaused)
        gui->popStyleColor(2);
    if (gui->isItemHovered())
        gui->setItemTooltip(isPaused ? "Resume" : "Pause");

    gui->sameLine(0.0f, btnGap);

    // ---- Stop button (icon) ------------------------------------------------
    gui->beginDisabled(isStopped);
    if (!isStopped)
    {
        gui->pushStyleColor(ImGuiCol_Button, kVec4(0.72f, 0.16f, 0.16f, 1.00f));
        gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0.88f, 0.26f, 0.26f, 1.00f));
    }
    if (gui->imageButton("GameStop", iconStop, kVec2(iconSize, iconSize)))
        pressStop();
    if (!isStopped)
        gui->popStyleColor(2);
    gui->endDisabled();
    if (gui->isItemHovered())
        gui->setItemTooltip("Stop and reset scene");

    gui->popStyleVar(); // FramePadding
    gui->popStyleVar(); // ItemSpacing

    gui->dummy(kVec2(0.0f, 0.0f)); // Vertical gap between toolbar and viewport

    // Resolve the requested aspect ratio (0 = free / fill the panel).
    float targetAspect = 0.0f;
    switch (aspectRatio)
    {
        case GameAspectRatio::Ratio3_2:   targetAspect = 3.0f / 2.0f;   break;
        case GameAspectRatio::Ratio4_3:   targetAspect = 4.0f / 3.0f;   break;
        case GameAspectRatio::Ratio5_4:   targetAspect = 5.0f / 4.0f;   break;
        case GameAspectRatio::Ratio16_9:  targetAspect = 16.0f / 9.0f;  break;
        case GameAspectRatio::Ratio16_10: targetAspect = 16.0f / 10.0f; break;
        case GameAspectRatio::Custom:
            if (customAspectW > 0.0f && customAspectH > 0.0f)
                targetAspect = customAspectW / customAspectH;
            break;
        case GameAspectRatio::Free:
        default:
            break;
    }

    // ---- Game viewport -----------------------------------------------------
    kVec2 avail = gui->getContentRegionAvail();
    if (avail.x > 0 && avail.y > 0)
    {
        int newW = (int)avail.x;
        int newH = (int)avail.y;

        // Letterbox to the requested aspect ratio when one is selected.
        float imgOffX = 0.0f;
        if (targetAspect > 0.0f)
        {
            if (avail.x / avail.y > targetAspect)
            {
                newH = (int)avail.y;
                newW = (int)((float)newH * targetAspect);
            }
            else
            {
                newW = (int)avail.x;
                newH = (int)((float)newW / targetAspect);
            }
            if (newW < 1) newW = 1;
            if (newH < 1) newH = 1;
            imgOffX = (avail.x - (float)newW) * 0.5f;
        }

        // Publish the viewport size. The game view is rendered by the main loop
        // into Manager::gameRenderer's FBO (through the game camera) before ImGui
        // draws; this panel only displays the resulting colour texture.
        width  = newW;
        height = newH;

        kCamera *gameCamera = findGameCamera();

        if (gameCamera)
        {
            // Update the audio listener position from the game camera every frame
            // while the game is running (no-op when stopped or no spatial audio).
            if (playState != GamePlayState::Stopped)
                manager->updateGameAudio(gameCamera);

            // Centre the (possibly letterboxed) view inside the panel.
            if (imgOffX > 0.0f)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + imgOffX);

            ImVec2 imgMin = ImGui::GetCursorScreenPos();
            ImTextureRef tex((ImTextureID)(uintptr_t)(manager->gameRenderer
                                                       ? manager->gameRenderer->getFboTexture()
                                                       : 0u));
            gui->setNextItemAllowOverlap();
            ImGui::Image(tex, ImVec2((float)newW, (float)newH), ImVec2(0, 1), ImVec2(1, 0));

            // ---- Ingame UI (.ui) overlays -----------------------------------
            // Every active scene object created from a .ui asset (dragged in
            // from the Project panel) draws its layout over the game view.
            {
                ImDrawList *fg = ImGui::GetWindowDrawList();
                ImVec2 imgMax(imgMin.x + (float)newW, imgMin.y + (float)newH);
                for (const auto &entry : manager->getObjectUiAssets())
                {
                    kObject *uiObj = manager->findObjectByUuid(entry.first);
                    if (!uiObj || !uiObj->getActive())
                        continue;
                    if (auto layout = manager->getGuiLayoutForAsset(entry.second))
                    {
                        // Resolve .ui image widgets to their project textures so
                        // the overlay draws the real images, fitted per widget.
                        auto resolveTex = [this](const std::string& uuid) -> GuiTextureInfo
                        {
                            GuiTextureInfo info;
                            if (kTexture2D* t = manager->getProjectTexture(uuid, "uiImage"))
                            {
                                if (t->getTextureID() != 0)
                                {
                                    info.glId = t->getTextureID();
                                    info.size = ImVec2((float)t->getWidth(), (float)t->getHeight());
                                }
                            }
                            return info;
                        };
                        renderGuiLayout(fg, *layout, imgMin, imgMax, resolveTex);
                    }
                }
            }
        }
        else
        {
            // No game camera → black screen with centered message
            ImVec2 pos = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(
                pos, ImVec2(pos.x + (float)newW, pos.y + (float)newH),
                IM_COL32(0, 0, 0, 255));

            const char *msg = "No Camera";
            ImVec2 ts = ImGui::CalcTextSize(msg);
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(pos.x + ((float)newW - ts.x) * 0.5f,
                       pos.y + ((float)newH - ts.y) * 0.5f),
                IM_COL32(150, 150, 150, 255), msg);

            ImGui::Dummy(ImVec2((float)newW, (float)newH));
        }
    }

    gui->windowEnd();
    gui->endDisabled();
}
