#pragma once
#include "kemena/kemena.h"
#include "manager.h"
#include <string>
#include <vector>
#include <filesystem>
#include <functional>

using namespace kemena;
namespace fs = std::filesystem;

// ===========================================================================
// Particle asset data structures
// ===========================================================================

/**
 * @brief A single keyframe value for a float property curve.
 */
struct ParticleKeyFloat
{
    float time  = 0.0f;  ///< Normalised time (0..1) across the emitter's lifetime.
    float value = 1.0f;  ///< Property value at this time.
};

/**
 * @brief A single keyframe value for a colour property curve.
 */
struct ParticleKeyColor
{
    float time  = 0.0f;               ///< Normalised time (0..1) across the emitter's lifetime.
    kVec4 value = kVec4(1,1,1,1);     ///< RGBA colour at this time.
};

/**
 * @brief A curve with keyframes for a float property over lifetime.
 */
struct ParticleCurveFloat
{
    std::vector<ParticleKeyFloat> keys;
};

/**
 * @brief A curve with keyframes for a colour property over lifetime.
 */
struct ParticleCurveColor
{
    std::vector<ParticleKeyColor> keys;
};

/**
 * @brief Emission shape types for a particle emitter.
 */
enum class ParticleEmitShape
{
    Point,
    Sphere,
    Cone,
    Box,
    Hemisphere,
    Circle,
    Ring,
    Line,
    Cylinder
};

/** @brief How each particle is drawn. */
enum class ParticleRenderMode
{
    Billboard,
    Mesh,
    Trail
};

/** @brief Blend function for the emitter. */
enum class ParticleBlendMode
{
    Alpha,
    Additive
};

/**
 * @brief A single emitter within a particle system asset.
 */
struct ParticleEmitterDef
{
    std::string uuid;
    std::string name = "Emitter";
    bool  active       = true;
    float startTime    = 0.0f;   ///< Seconds into the system when this emitter activates.
    float endTime      = 5.0f;   ///< Seconds into the system when this emitter stops (0 = forever).
    bool  forever      = false;  ///< If true, the emitter never stops (looping systems).

    // Pre-load / instant emission
    float prewarm       = 0.0f;  ///< Seconds simulated before the system starts (pre-loaded look).
    int   preEmitCount  = 0;     ///< Particles emitted instantly on start.
    std::vector<kParticle::Burst> bursts; ///< One-shot bursts (time, count) per cycle.

    // Emission
    float emissionRate  = 10.0f;  ///< Particles emitted per second.
    int   maxParticles  = 100;    ///< Maximum live particles at once.
    float lifetime      = 2.0f;   ///< Base particle lifetime in seconds.
    float lifetimeVar   = 0.0f;   ///< Random variance added to lifetime.

    // Velocity
    float speed         = 1.0f;   ///< Base emission speed.
    float speedVar      = 0.2f;   ///< Random speed variance.
    kVec3 startVelocity = kVec3(0.0f, 1.0f, 0.0f); ///< Base direction of emission.
    kVec3 velocityVariance = kVec3(0.1f, 0.1f, 0.1f); ///< Per-axis random direction spread.
    float gravityScale  = 1.0f;   ///< Gravity multiplier.

    // Emission shape
    ParticleEmitShape shape     = ParticleEmitShape::Cone;
    kVec3             shapeSize = kVec3(0.5f, 1.0f, 0.5f); ///< Half-extents / radius.
    bool              shapeSurface = false; ///< Emit from the surface instead of the volume.

    // Simulation space
    bool localSpace = false; ///< true = particles follow the emitter transform; false = world space.

    // Visual
    kVec4 colorStart = kVec4(1,1,1,1);
    kVec4 colorEnd   = kVec4(1,1,1,0);
    float sizeStart  = 0.1f;
    float sizeEnd    = 0.0f;
    float startRotation = 0.0f;
    float rotationVar   = 0.0f;
    float angularVelocity = 0.0f;
    float angularVelocityVar = 0.0f;

    // Sprite / mesh / trail rendering
    std::string spritePath;   ///< Optional sprite texture path (billboard / trail).
    std::string meshUuid;     ///< Optional 3D mesh asset UUID (mesh particles).
    std::string materialUuid; ///< Optional material UUID for the mesh.
    ParticleRenderMode renderMode = ParticleRenderMode::Billboard;
    ParticleBlendMode  blendMode  = ParticleBlendMode::Alpha;
    int   spriteColumns = 1;
    int   spriteRows    = 1;
    float spriteFps     = 0.0f;
    bool  spriteAnimate = true;
    bool  spriteRandomFrame = true;
    // Optional crop rectangle selecting a sub-region of the sprite sheet
    // texture. Normalized (u0, v0, u1, v1) in 0..1 texture space; the
    // Columns x Rows grid is laid out inside this rectangle.
    bool  spriteCropEnabled = false;
    float spriteCropRect[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    float meshScale     = 1.0f;
    float trailWidth    = 0.05f;
    float trailTime     = 0.3f;
    int   trailSegments = 8;

    // Audio — sound effect played when the emitter (re)starts its cycle.
    std::string audioUuid;          ///< Project audio asset UUID.
    std::string audioPath;          ///< Resolved audio file path.
    float audioVolume  = 1.0f;      ///< Playback volume (0 = silent, 1 = full).
    bool  audioLoop    = false;     ///< Loop the sound while the emitter runs.
    float audioFadeIn  = 0.0f;      ///< Fade-in duration in seconds.
    float audioFadeOut = 0.0f;      ///< Fade-out duration in seconds.

    // Physics
    bool  physicsEnabled = false;
    float physicsMass    = 0.1f;
    float physicsDrag    = 0.0f;
    bool  collideGround  = false;
    float groundY        = 0.0f;
    float bounce         = 0.5f;
    float friction       = 0.2f;

    // Affectors
    std::vector<kParticle::Affector> affectors;

    // Curves (size/color/speed over lifetime)
    ParticleCurveFloat sizeOverLifetime;
    ParticleCurveColor colorOverLifetime;
    ParticleCurveFloat speedOverLifetime;

    // Serialisation
    nlohmann::json toJson() const;
    void fromJson(const nlohmann::json& j);
};

/**
 * @brief Full .particle document loaded into the editor.
 */
struct ParticleDoc
{
    std::string uuid;
    std::string name;
    float       duration = 5.0f;  ///< Total system duration in seconds.
    bool        looping  = true;
    std::vector<ParticleEmitterDef> emitters;

    bool dirty = false;

    nlohmann::json toJson() const;
    void fromJson(const nlohmann::json& j);
};

/**
 * @brief Parse a .particle file from disk into @p out.
 * @return false when the file cannot be opened or parsed.
 */
bool loadParticleDocFromFile(const std::string& path, ParticleDoc& out);

/**
 * @brief Convert a ParticleDoc into runtime kParticle emitter descriptors.
 *
 * Standalone form of PanelParticle::buildRuntimeEmitters(), used by consumers
 * that play .particle assets outside a scene (e.g. the in-game UI Particle
 * widget).
 *
 * @param doc              Document to convert.
 * @param resolveMeshPath  Optional resolver mapping mesh asset UUID -> file path.
 * @param resolveAudioPath Optional resolver mapping audio asset UUID -> file path.
 */
std::vector<kParticle> buildParticleRuntimeEmitters(
    const ParticleDoc& doc,
    const std::function<std::string(const std::string&)>& resolveMeshPath = {},
    const std::function<std::string(const std::string&)>& resolveAudioPath = {});

// ===========================================================================
// Particle Editor Panel
// ===========================================================================

/**
 * @brief Particle system editor with a timeline for emitter scheduling.
 *
 * Works with .particle files. Each emitter is shown as a horizontal bar on the
 * timeline, with per-emitter property editing in the detail panel below.
 * The current document is also simulated live in the preview world (Particle
 * Preview mode) and can be attached to a scene object as particle components.
 */
class PanelParticle
{
public:
    bool focused = false;

    /** @brief Logical size of the embedded preview window (set while drawing). */
    int   previewWidth  = 0;
    int   previewHeight = 0;

    /** @brief User-chosen preview viewport height in pixels (0 = automatic default). */
    float previewViewportHeight = 0.0f;

    PanelParticle(kGuiManager* setGui, Manager* setManager);

    void draw(bool& isOpened);

    /** @brief Open a .particle file into the editor. */
    void openFile(const std::string& path);

    void saveCurrent() { saveDoc(); }

    /** @brief Path of the currently open .particle file ("" when unsaved). */
    std::string getFilePath() const { return filePath; }

    /** @brief Current document (read-only). */
    const ParticleDoc &getDocument() const { return doc; }
    /** @brief Current document (mutable — call markDirty afterwards). */
    ParticleDoc &getDocumentMutable() { return doc; }

    /** @brief Converts the document's emitters into runtime descriptors. */
    std::vector<kParticle> buildRuntimeEmitters() const;

    /** @brief Saves the current document to an explicit path. */
    bool saveTo(const std::string &path);

    /** @brief Creates a new empty document (toolbar New). */
    void newDocument();

    /** @brief Marks the document modified and bumps the preview revision. */
    void markDirty() { doc.dirty = true; ++revision; if (doc.uuid.empty()) doc.uuid = generateUuid(); }

    /** @brief Revision counter used by the preview world to detect edits. */
    uint64_t getRevision() const { return revision; }

    bool isDirty() const { return doc.dirty; }
    bool isPreviewPlaying() const { return isPlaying; }
    void setPreviewPlaying(bool playing);
    float getPreviewTime() const { return currentTime; }
    void setPreviewTime(float time);

    /**
     * @brief Copies the document's emitters to the selected scene object.
     * @return true when an object was selected and the components were replaced.
     */
    bool attachToSelectedObject();

    /** @brief Resolves a project asset path for preview/attach use. */
    std::string resolveAssetPath(const std::string &path) const;

    /** @brief Adds a default emitter (toolbar/MCP) and returns its index. */
    int addEmitterPublic(const std::string &name = "");
    /** @brief Removes an emitter by index. Returns false for an invalid index. */
    bool removeEmitterPublic(int index);

private:
    kGuiManager* gui     = nullptr;
    Manager*     manager = nullptr;

    ParticleDoc doc;
    std::string filePath;
    uint64_t    revision = 0; ///< Incremented on every document edit.

    // --- Timeline state ---
    float timelineZoom   = 1.0f;
    float timelineScroll = 0.0f;
    float currentTime    = 0.0f;
    bool  isPlaying      = false;
    bool  loopPlayback   = true;

    int  selectedEmitter = -1;  ///< Index of the emitter being edited in the detail panel.

    // --- UI constants ---
    static constexpr float TIMELINE_HEADER_H = 28.f;
    static constexpr float EMITTER_ROW_H     = 36.f;
    static constexpr float LABEL_W           = 140.f;
    static constexpr float TRACK_START_X     = 150.f;

    // --- Methods ---
    void drawToolbar();
    void drawPreviewViewport();
    void drawTimeline();
    void drawEmitterDetail();

    // Timeline helpers
    float timeToScreenX(float time, float originX, float width) const;
    float screenXToTime(float sx, float originX, float width) const;

    // File I/O
    void newDoc();
    void saveDoc();
    void saveDocAs();
    void loadDoc(const std::string& path);

    void addEmitter();
    void removeEmitter(int index);
    void duplicateEmitter(int index);

    static std::string generateUuid();
    static void SDLCALL saveParticleCallback(void* userdata, const char* const* filelist, int filter);
};
