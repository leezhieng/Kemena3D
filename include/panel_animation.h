#pragma once
#include "kemena/kemena.h"
#include "manager.h"
#include "scene_state_snapshot.h"
#include "gui_animation.h"
#include <memory>
#include <string>
#include <vector>
#include <filesystem>
#include <unordered_map>

// Declared here (instead of including panel_gui.h) so this header can be
// included from manager.h without an include cycle; the .cpp sees the full
// definitions through manager.h.
struct GuiWidget;
struct GuiLayout;

using namespace kemena;
namespace fs = std::filesystem;

// ===========================================================================
// Keyframe & Track data structures
// ===========================================================================

/**
 * @brief Supported easing types for keyframe interpolation.
 */
enum class AnimEasing
{
    Linear,
    Step,
    EaseIn,
    EaseOut,
    EaseInOut,
    CubicIn,
    CubicOut,
    CubicInOut,
    SineIn,
    SineOut,
    SineInOut
};

/**
 * @brief A single keyframe on a property track.
 */
struct AnimKeyframe
{
    float   time  = 0.0f;  ///< Time in seconds on the timeline.
    kVec3   value = {0,0,0}; ///< Value (position/rotation/scale).
    AnimEasing easing = AnimEasing::Linear;

    // Tangent handles for cubic bezier interpolation (in value-space)
    kVec3 leftTangent  = {0,0,0};
    kVec3 rightTangent = {0,0,0};
};

/**
 * @brief Type of property being animated on a track.
 *
 * The first five animate a scene object's transform (or trigger script events).
 * The Ui* channels animate a single widget inside the .ui layout displayed by a
 * UI scene object; the track carries the widget id and the value is the
 * widget's new field value (reference units for X/Y, degrees for Rotation,
 * 0..1 for Opacity).
 */
enum class AnimTrackProperty
{
    Position,
    Rotation,
    Scale,
    LookAt, ///< Camera look-at target (world position).
    Event,  ///< Special track for script-trigger events.
    UiX,        ///< Widget x in reference units.
    UiY,        ///< Widget y in reference units.
    UiScale,    ///< Uniform widget scale.
    UiRotation, ///< Widget rotation in degrees.
    UiOpacity,  ///< Widget opacity (0..1), multiplies the subtree.
    UiFrame,    ///< Image flipbook spritesheet frame (0 .. columns*rows-1).
    ObjectProperty ///< Any animatable object/component variable (see propertyPath).
};

/** @brief True for the UI widget channels (UiX..UiOpacity). */
bool animTrackPropertyIsUi(AnimTrackProperty p);

/**
 * @brief Channel index for a UI track property (matches GuiWidgetChannel), or -1.
 */
int animTrackUiChannel(AnimTrackProperty p);

/**
 * @brief A single event keyframe that calls a script function.
 */
struct AnimEventKeyframe
{
    float       time     = 0.0f;
    std::string functionName; ///< Name of the script function to call.
    std::string params;       ///< Optional JSON parameter payload.
    std::string objectUuid;   ///< Target object (empty = every object) whose scripts are searched.
    std::string objectName;   ///< Display name of the target object.
};

/**
 * @brief A timed audio cue played by the cinematic player.
 *
 * Supports fade-in/out durations and an optional cross-fade to a target clip
 * once the primary clip has finished playing.
 */
struct AnimAudioCue
{
    float       time        = 0.0f; ///< Timeline time (seconds) at which the cue fires.
    std::string audioUuid;          ///< Project audio asset UUID.
    std::string audioName;          ///< Display name of the clip.
    std::string audioFile;          ///< Resolved audio path (stored relative to the project).
    float       volume      = 1.0f; ///< Playback volume (0 = silent, 1 = full).
    bool        loop        = false;///< Loop the clip (ignored when cross-fading).
    float       fadeIn      = 0.0f; ///< Fade-in duration in seconds.
    float       fadeOut     = 0.0f; ///< Fade-out duration when the cinematic ends.
    std::string crossFadeTargetUuid;///< Audio asset UUID to cross-fade to at clip end.
    std::string crossFadeTargetFile;///< Resolved path of the cross-fade target.
    float       crossFadeDuration = 0.0f; ///< Cross-fade duration in seconds.
};

/**
 * @brief A property track belonging to one scene object (or one UI widget).
 */
struct AnimTrack
{
    std::string          objectUuid;       ///< Scene object UUID (or "self").
    std::string          objectName;       ///< Display name.
    AnimTrackProperty    property   = AnimTrackProperty::Position;
    std::string          propertyPath;     ///< ObjectProperty: canonical variable path (e.g. "Light.Power").
    int                  widgetId   = -1;  ///< UI track: target widget id in the object's .ui layout.
    std::string          widgetName;       ///< UI track: widget display name.
    std::vector<AnimKeyframe> keyframes;   ///< Sorted by time.

    /** @brief True when this track animates a UI widget rather than the scene object. */
    bool isUi() const { return animTrackPropertyIsUi(property); }
};

// ===========================================================================
// Top-level animation document
// ===========================================================================

/**
 * @brief Full .cinematic document loaded into the editor.
 */
struct AnimationDoc
{
    std::string uuid;
    std::string name;
    std::string type = "scene";  ///< Cinematic documents are always scene animations.

    float       duration = 5.0f;  ///< Total animation length in seconds.
    float       fps      = 30.0f; ///< Timeline frames-per-second display.
    std::vector<AnimTrack> tracks; ///< Per-object per-property tracks.
    std::vector<AnimEventKeyframe> events; ///< Global event keyframes.
    std::vector<AnimAudioCue> audioCues; ///< Timed audio cues (fades / cross-fades).

    // ---- Cinematic presentation ------------------------------------------
    std::string cameraUuid;                ///< Camera object to switch to (empty = keep the game camera).
    std::string cameraName;                ///< Display name of that camera.

    std::string transitionType = "cut";    ///< cut | fade | blend | fade_blend.
    float       transitionDuration = 1.0f; ///< Start transition length in seconds.
    std::string transitionEasing = "Linear"; ///< Easing used by the blend part.
    kVec3       transitionFadeColor = {0.0f, 0.0f, 0.0f};

    std::string endMode = "pause";         ///< pause = hold final frame & camera; return = back to the game camera.
    float       endFade = 0.0f;            ///< Fade duration when returning to the game camera.
    kVec3       endFadeColor = {0.0f, 0.0f, 0.0f};

    bool dirty = false;

    /** @brief Serialize to JSON. */
    nlohmann::json toJson() const;

    /** @brief Deserialize from JSON. */
    void fromJson(const nlohmann::json& j);

    /** @brief Add a keyframe to a track (creates track if needed). */
    void addKeyframe(const std::string& objUuid, const std::string& objName,
                     AnimTrackProperty prop, float time, kVec3 value,
                     int widgetId = -1, const std::string& widgetName = {},
                     const std::string& customProp = {});

    /** @brief Remove a keyframe from a track at the given time. */
    void removeKeyframe(const std::string& objUuid, AnimTrackProperty prop, float time,
                        int widgetId = -1, const std::string& customProp = {});

    /**
     * @brief Get a track by object UUID and property, or nullptr.
     *
     * UI widget tracks are additionally keyed by @p widgetId so several widgets
     * of the same layout can animate the same channel independently. Object
     * property tracks are keyed by @p customProp when @p prop is ObjectProperty.
     */
    AnimTrack* findTrack(const std::string& objUuid, AnimTrackProperty prop, int widgetId = -1,
                         const std::string& customProp = {});

    /** @brief Get interpolated value at a given time (for preview). */
    kVec3 evaluate(const std::string& objUuid, AnimTrackProperty prop, float time,
                   int widgetId = -1, const std::string& customProp = {}) const;

    /** @brief Get sorted unique object UUIDs used in tracks. */
    std::vector<std::string> getTrackObjects() const;

    /** @brief Sort all keyframes by time. */
    void sortKeyframes();
};

// ===========================================================================
// Cinematic Editor Panel
// ===========================================================================

/**
 * @brief Cinematic editing panel with Dopesheet and Graph (curve) tabs.
 *
 * Works with .cinematic files — editable scene-object animation keyframe tracks
 * for position/rotation/scale plus script events.
 */
class PanelAnimation
{
public:
    bool focused = false;

    PanelAnimation(kGuiManager* setGui, Manager* setManager);

    void draw(bool& isOpened);

    /** @brief Open a .cinematic file into the editor. */
    void openFile(const std::string& path);

    void saveCurrent() { saveDoc(); }

    /** @brief Returns the currently open .cinematic file path ("" when unsaved). */
    std::string getFilePath() const { return filePath; }

    /** @brief Currently loaded cinematic document (read-only). */
    const AnimationDoc &getDocument() const { return doc; }

    /** @brief Currently loaded cinematic document (mutable; caller marks dirty). */
    AnimationDoc &getDocumentMutable() { return doc; }

    /** @brief Saves the current document to an explicit path (updates filePath). */
    bool saveTo(const std::string &path);

    /** @brief Marks the current document as modified. */
    void markDirty() { doc.dirty = true; }

    /** @brief Starts a new empty document (same as the toolbar New button). */
    void newDocument() { newDoc(); }

    /** @brief Enables/disables the editor's isolated preview mode. */
    void setPreviewPlaying(bool playing);

    /** @brief Whether the isolated timeline preview is playing. */
    bool isPreviewPlaying() const { return isPlaying; }

    /** @brief Current timestamp of the timeline preview/cursor (seconds). */
    float getPreviewTime() const { return currentTime; }

    /** @brief Seeks the isolated preview to @p time (enters edit mode if needed). */
    void setPreviewTime(float time);

    /**
     * @brief Evaluate the document's UI widget tracks at the preview time.
     *
     * Used by the Game panel to draw the cinematic preview: while isolated
     * cinematic editing is active, every UI track targeting @p uiObjectUuid is
     * sampled at the current timeline cursor and written into @p out (widget id
     * -> overridden fields). The cached .ui layout itself is never modified.
     *
     * @return true when at least one override was written.
     */
    bool collectPreviewUiOverrides(const kString& uiObjectUuid, GuiWidgetOverrideMap& out) const;

    /** @brief Whether the isolated (Edit Cinematic) editing mode is active. */
    bool isCinematicEditing() const { return cinematicEditing; }

    /**
     * @brief Enable/disable isolated cinematic editing.
     *
     * Idempotent. On a false->true transition it captures a full snapshot of
     * the current scene once, so everything the cinematic editor touches stays
     * isolated and can be reverted. On true->false it restores that snapshot,
     * discards the isolated edits and clears the flag — the same revert the
     * Game panel performs when playback stops. Re-enabling while already
     * editing does NOT overwrite the active snapshot.
     */
    void setCinematicEditing(bool enabled);

    // -----------------------------------------------------------------------
    // Selected keyframe value editing
    // -----------------------------------------------------------------------

    /**
     * @brief Description of the track / keyframe currently selected in the editor.
     *
     * Drives the value strip above the timeline and the "Cinematic Keyframe"
     * form the Inspector renders while the Cinematic editor is focused. UI
     * widget tracks have no gizmo in the viewport, so this is the only place
     * their animated variable can be set.
     */
    struct SelectedKeyInfo
    {
        bool        valid     = false; ///< A non-event track is selected.
        bool        hasKey    = false; ///< A keyframe (not just the track row) is selected.
        bool        scalar    = false; ///< Single-component value carried in value.x.
        bool        integer   = false; ///< Value is an integer (spritesheet frame).
        std::string trackLabel;        ///< e.g. "Button UI X" / "Player Pos".
        std::string propertyLabel;     ///< e.g. "UiX" / "Position" / "Light.Power".
        float       time  = 0.0f;      ///< Selected key time, or the cursor when no key is selected.
        kVec3       value = {0,0,0};   ///< Selected key value, or the value sampled at the cursor.
    };

    /** @brief Describes the selected track/keyframe (false when nothing editable is selected). */
    bool getSelectedKeyInfo(SelectedKeyInfo& out) const;

    /** @brief Whether a non-event track (or keyframe) is selected and can be edited. */
    bool hasSelectedKey() const;

    /**
     * @brief Writes @p value to the selected keyframe, or keys it at the timeline
     *        cursor when only the track is selected (empty or key-less selection).
     */
    bool setSelectedKeyValue(const kVec3& value);

    /** @brief Writes a keyframe carrying @p value at the timeline cursor and selects it. */
    bool keySelectedTrackAtCursor(const kVec3& value);

    /** @brief Draws the "Cinematic Keyframe" form in the Inspector panel. */
    void drawSelectedInspector();

private:
    kGuiManager* gui     = nullptr;
    Manager*     manager = nullptr;

    AnimationDoc doc;
    std::string  filePath;

    // Active tab
    int activeTab = 0; ///< 0 = Dopesheet Editor, 1 = Graph Editor
    bool wasOpened = false; ///< Tracks open/close so the panel focuses its dock tab on (re)open.

    // -----------------------------------------------------------------------
    // Isolated cinematic editing ("Edit Cinematic")
    // -----------------------------------------------------------------------
    bool cinematicEditing = false; ///< When true, cinematic edits are isolated from the real scene.
    std::vector<ObjectTransformSnapshot> sceneSnapshot; ///< Scene captured when cinematicEditing turned on.
    bool projectSavedBeforeEdit = true; ///< projectSaved captured when edit mode began (restored on exit).

    // -----------------------------------------------------------------------
    // Timeline state
    // -----------------------------------------------------------------------
    float timelineZoom    = 1.0f;  ///< Horizontal zoom.
    float timelineScroll  = 0.0f;  ///< Horizontal scroll offset in seconds.
    float timelineScrollY = 0.0f;  ///< Vertical scroll offset in pixels (track rows).
    float currentTime     = 0.0f;  ///< Current playback cursor position.
    bool  isPlaying       = false;
    bool  isDraggingTime  = false;
    bool  loopPlayback    = true;

    // Selected keyframe for editing
    int    selectedTrackIdx   = -1;
    int    selectedKeyframeIdx = -1;

    // Keyframe drag (dopesheet): move the selected key along the timeline.
    bool  isDraggingKeyframe = false;
    int   dragKeyTrackIdx    = -1;
    int   dragKeyOrigIdx     = -1;
    float dragKeyStartTime   = 0.0f;

    // Deferred "which variable to animate" picker (second stage of Add Object Track).
    bool        requestObjectPropertyPicker = false;
    std::string pendingObjectUuid;
    std::string pendingObjectName;

    // Last time the cinematic pose was pushed into the scene. Used so scrubbing
    // and playback pose the scene, while gizmo edits are not immediately
    // overwritten on every UI frame.
    float  lastPreviewTime = -1.0f;

    // Transient feedback shown in the dopesheet toolbar (e.g. after "Set Key").
    std::string statusMessage;
    double      statusMessageUntil = 0.0;

    // Deferred popup open requests. OpenPopup() must be called at the same ID
    // scope as BeginPopup(); the toolbar buttons live inside a tab item (which
    // pushes an extra ID), so requests are queued and flushed by drawPopups()
    // at the window root scope.
    bool requestAddObjectTrack  = false;
    bool requestAddUiTrack      = false;
    bool requestAddEventKeyframe = false;
    bool requestAddAudioCue = false;
    bool requestCinematicSettings = false;

    // Track visibility
    bool showPositionTracks = true;
    bool showRotationTracks = true;
    bool showScaleTracks    = true;
    bool showLookAtTracks   = true;
    bool showEventTracks    = true;
    bool showUiTracks       = true;
    bool showAudioTracks    = true;
    bool showObjectPropertyTracks = true;

    // Unified undo/redo: last committed document snapshot (shared Manager::undoRedo).
    std::string undoBaselineJson;

    // -----------------------------------------------------------------------
    // Graph (curve) editor state
    // -----------------------------------------------------------------------
    float graphZoomX    = 1.0f;
    float graphZoomY    = 1.0f;
    float graphOffsetX  = 0.0f;
    float graphOffsetY  = 0.0f;

    int    graphSelectedTrack   = -1;
    int    graphSelectedKey     = -1;
    bool   isDraggingGraphKey   = false;
    bool   isPanningGraph       = false;

    // -----------------------------------------------------------------------
    // UI constants
    // -----------------------------------------------------------------------
    static constexpr float TIMELINE_HEADER_H = 24.f;  ///< Time ruler height.
    static constexpr float TRACK_ROW_H       = 28.f;  ///< Height per track row.
    static constexpr float TRACK_LABEL_W     = 160.f; ///< Width of the track label column.
    static constexpr float KEYFRAME_RADIUS   = 4.f;   ///< Keyframe dot radius.
    static constexpr float KEYFRAME_HIT_R    = 7.f;   ///< Keyframe hit-test radius.

    // -----------------------------------------------------------------------
    // Methods
    // -----------------------------------------------------------------------
    void drawToolbar();
    void drawTimelineTab();
    void drawGraphEditorTab();

    /** @brief Draw all modal/popup dialogs at the window root ID scope. */
    void drawPopups();

    // Timeline sub-drawing
    void drawTimeRuler(ImDrawList* dl, ImVec2 origin, float width);
    void drawTrackRow(ImDrawList* dl, int trackIdx, ImVec2 rowOrigin, float width);
    void drawKeyframeDiamond(ImDrawList* dl, ImVec2 center, bool selected, ImU32 color);
    void drawPlaybackCursor(ImDrawList* dl, float cursorX, float topY, float height);

    /** @brief Draws the end-of-cinematic marker (vertical line at doc.duration). */
    void drawEndFrameMarker(ImDrawList* dl, float originX, float width,
                            float topY, float height) const;

    // Graph editor sub-drawing
    void drawGraphGrid(ImDrawList* dl, ImVec2 origin, ImVec2 size);
    void drawGraphCurve(ImDrawList* dl, const AnimTrack& track, ImVec2 origin, ImVec2 size, int channel);

    // Helpers
    float timeToScreen(float time, float originX, float width) const;
    float screenToTime(float screenX, float originX, float width) const;
    float valueToGraphY(float val, float originY, float height) const;
    float graphYToValue(float screenY, float originY, float height) const;

    void newDoc();
    void saveDoc();
    void saveDocAs();
    void loadDoc(const std::string& path);

    /** @brief Push pending cinematic document edits onto the shared undo history. */
    void syncUndoSnapshot();

    /** @brief Apply a serialized document snapshot (undo/redo callback). */
    void applyDocSnapshot(const std::string& jsonText);

    /** @brief Add a scene object track by picking from the scene. */
    void promptAddObjectTrack();

    /** @brief Add a UI widget track by picking a .ui scene object and one of its widgets. */
    void promptAddUiTrack();

    /** @brief Create Position/Rotation/Scale tracks for a scene object and select them. */
    void addDefaultTracksForObject(kObject* obj);

    /** @brief Create a single track for one animatable variable of @p obj. */
    void addPropertyTrackForObject(kObject* obj, const std::string& propertyPath);

    /** @brief Create X/Y/Scale/Rotation/Opacity UI tracks for a widget and select the first. */
    void addDefaultTracksForUiWidget(const kString& uiObjectUuid, const kString& objectName,
                                     const GuiWidget& widget, bool includeFrame = false);

    /** @brief Resolve the live .ui layout a UI widget track targets (nullptr when unavailable). */
    std::shared_ptr<GuiLayout> findUiTrackLayout(const AnimTrack& track) const;

    /** @brief Pose the scene objects from this document at the given time. */
    void applyCinematicPreview(float time);

    /** @brief Show a short-lived message in the dopesheet toolbar. */
    void setStatusMessage(const std::string& msg, double seconds = 3.0);

    /** @brief Look up a scene object by UUID, or nullptr when it is not in the scene. */
    kObject* findSceneObject(const std::string& uuid) const;

    /** @brief Add a keyframe at the current time on the selected track. */
    void addKeyframeAtCursor();

    /** @brief Delete the selected keyframe. */
    void deleteSelectedKeyframe();

    /** @brief Resolves the active (track, keyframe) selection; the key index may be -1. */
    bool getActiveTrackKeySelection(int& trackIdx, int& keyIdx) const;

    /** @brief Value shown for the selected track/key (key value, cursor sample or authored value). */
    kVec3 sampleSelectedTrackValue(const AnimTrack& track, int keyIdx) const;

    /** @brief Draws the "Selected Key" value strip above the dopesheet canvas. */
    void drawSelectedKeyEditor();

    /** @brief Delete the currently selected track (object / UI / property track). */
    void deleteSelectedTrack();

    /** @brief Scan the scene for objects to offer in the add-track dialog. */
    std::vector<kObject*> getSceneObjects() const;

    static std::string generateUuid();
    static void SDLCALL saveAnimCallback(void* userdata, const char* const* filelist, int filter);
};
