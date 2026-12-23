#include "panel_animation.h"
#include "panel_game.h"
#include "imgui.h"
#include "imgui_internal.h"
#include <SDL3/SDL_dialog.h>
#include <fstream>
#include <sstream>
#include <chrono>
#include <random>
#include <algorithm>
#include <cmath>

namespace fs = std::filesystem;
using json = nlohmann::json;

// ===========================================================================
// Helpers
// ===========================================================================

static ImU32 toImU32(ImVec4 c)
{
    return IM_COL32((int)(c.x * 255), (int)(c.y * 255), (int)(c.z * 255), (int)(c.w * 255));
}

static ImVec2 operator+(ImVec2 a, ImVec2 b) { return { a.x + b.x, a.y + b.y }; }
static ImVec2 operator-(ImVec2 a, ImVec2 b) { return { a.x - b.x, a.y - b.y }; }
static ImVec2 operator*(ImVec2 a, float s)  { return { a.x * s,   a.y * s   }; }

static const char* easingName(AnimEasing e)
{
    switch (e)
    {
        case AnimEasing::Linear:    return "Linear";
        case AnimEasing::Step:      return "Step";
        case AnimEasing::EaseIn:    return "Ease In";
        case AnimEasing::EaseOut:   return "Ease Out";
        case AnimEasing::EaseInOut: return "Ease In/Out";
        case AnimEasing::CubicIn:   return "Cubic In";
        case AnimEasing::CubicOut:  return "Cubic Out";
        case AnimEasing::CubicInOut:return "Cubic In/Out";
        case AnimEasing::SineIn:    return "Sine In";
        case AnimEasing::SineOut:   return "Sine Out";
        case AnimEasing::SineInOut: return "Sine In/Out";
    }
    return "Linear";
}

static AnimEasing easingFromName(const std::string& n)
{
    if (n == "Step")       return AnimEasing::Step;
    if (n == "Ease In")    return AnimEasing::EaseIn;
    if (n == "Ease Out")   return AnimEasing::EaseOut;
    if (n == "Ease In/Out")return AnimEasing::EaseInOut;
    if (n == "Cubic In")   return AnimEasing::CubicIn;
    if (n == "Cubic Out")  return AnimEasing::CubicOut;
    if (n == "Cubic In/Out")return AnimEasing::CubicInOut;
    if (n == "Sine In")    return AnimEasing::SineIn;
    if (n == "Sine Out")   return AnimEasing::SineOut;
    if (n == "Sine In/Out")return AnimEasing::SineInOut;
    return AnimEasing::Linear;
}

static const char* trackPropName(AnimTrackProperty p)
{
    switch (p)
    {
        case AnimTrackProperty::Position:   return "Position";
        case AnimTrackProperty::Rotation:   return "Rotation";
        case AnimTrackProperty::Scale:      return "Scale";
        case AnimTrackProperty::LookAt:     return "LookAt";
        case AnimTrackProperty::Event:      return "Event";
        case AnimTrackProperty::UiX:        return "UiX";
        case AnimTrackProperty::UiY:        return "UiY";
        case AnimTrackProperty::UiScale:    return "UiScale";
        case AnimTrackProperty::UiRotation: return "UiRotation";
        case AnimTrackProperty::UiOpacity:  return "UiOpacity";
        case AnimTrackProperty::UiFrame:    return "UiFrame";
    }
    return "?";
}

static const char* trackPropShortName(AnimTrackProperty p)
{
    switch (p)
    {
        case AnimTrackProperty::Position:   return "Pos";
        case AnimTrackProperty::Rotation:   return "Rot";
        case AnimTrackProperty::Scale:      return "Scl";
        case AnimTrackProperty::LookAt:     return "LA";
        case AnimTrackProperty::Event:      return "Evt";
        case AnimTrackProperty::UiX:        return "UI X";
        case AnimTrackProperty::UiY:        return "UI Y";
        case AnimTrackProperty::UiScale:    return "UI Scl";
        case AnimTrackProperty::UiRotation: return "UI Rot";
        case AnimTrackProperty::UiOpacity:  return "UI Op";
        case AnimTrackProperty::UiFrame:    return "UI Frm";
    }
    return "?";
}

static ImU32 trackColor(AnimTrackProperty p)
{
    switch (p)
    {
        case AnimTrackProperty::Position:   return IM_COL32(100, 180, 255, 220);
        case AnimTrackProperty::Rotation:   return IM_COL32(100, 255, 140, 220);
        case AnimTrackProperty::Scale:      return IM_COL32(255, 200, 80,  220);
        case AnimTrackProperty::LookAt:     return IM_COL32(80, 220, 255, 220);
        case AnimTrackProperty::Event:      return IM_COL32(255, 100, 100, 220);
        case AnimTrackProperty::UiX:        return IM_COL32(130, 160, 255, 220);
        case AnimTrackProperty::UiY:        return IM_COL32(130, 220, 255, 220);
        case AnimTrackProperty::UiScale:    return IM_COL32(255, 190, 130, 220);
        case AnimTrackProperty::UiRotation: return IM_COL32(220, 160, 255, 220);
        case AnimTrackProperty::UiOpacity:  return IM_COL32(255, 140, 190, 220);
        case AnimTrackProperty::UiFrame:    return IM_COL32(170, 255, 190, 220);
    }
    return IM_COL32(200, 200, 200, 220);
}

bool animTrackPropertyIsUi(AnimTrackProperty p)
{
    switch (p)
    {
        case AnimTrackProperty::UiX:
        case AnimTrackProperty::UiY:
        case AnimTrackProperty::UiScale:
        case AnimTrackProperty::UiRotation:
        case AnimTrackProperty::UiOpacity:
        case AnimTrackProperty::UiFrame:
            return true;
        default:
            return false;
    }
}

int animTrackUiChannel(AnimTrackProperty p)
{
    switch (p)
    {
        case AnimTrackProperty::UiX:        return (int)GuiWidgetChannel::X;
        case AnimTrackProperty::UiY:        return (int)GuiWidgetChannel::Y;
        case AnimTrackProperty::UiScale:    return (int)GuiWidgetChannel::Scale;
        case AnimTrackProperty::UiRotation: return (int)GuiWidgetChannel::Rotation;
        case AnimTrackProperty::UiOpacity:  return (int)GuiWidgetChannel::Opacity;
        case AnimTrackProperty::UiFrame:    return (int)GuiWidgetChannel::Frame;
        default: return -1;
    }
}

/** @brief Label shown in the dopesheet / graph track lists. */
static std::string trackDisplayLabel(const AnimTrack& t)
{
    std::string label = t.objectName;
    if (animTrackPropertyIsUi(t.property) && !t.widgetName.empty())
        label += "." + t.widgetName;
    label += " ";
    label += trackPropShortName(t.property);
    return label;
}

static float lerp(float a, float b, float t) { return a + (b - a) * t; }
static kVec3 lerp(kVec3 a, kVec3 b, float t) { return a + (b - a) * t; }

/** @brief Converts an absolute asset path to a project-relative path when possible. */
static std::string animationProjectRelativePath(Manager *manager, const std::string &path)
{
    if (path.empty() || !manager || manager->projectPath.empty())
        return path;
    std::error_code ec;
    fs::path p(path);
    if (!p.is_absolute())
        return p.generic_string();
    fs::path base(manager->projectPath.c_str());
    fs::path rel = fs::relative(p, base, ec);
    if (!ec && !rel.empty() && rel.generic_string().rfind("..", 0) != 0)
        return rel.generic_string();
    return path;
}

static float applyEasing(float t, AnimEasing e)
{
    switch (e)
    {
        case AnimEasing::Linear:    return t;
        case AnimEasing::Step:      return t < 1.0f ? 0.0f : 1.0f;
        case AnimEasing::EaseIn:    return t * t;
        case AnimEasing::EaseOut:   return 1.0f - (1.0f - t) * (1.0f - t);
        case AnimEasing::EaseInOut: return t < 0.5f ? 2.0f * t * t : 1.0f - (float)pow(-2.0f * t + 2.0f, 2.0f) * 0.5f;
        case AnimEasing::CubicIn:   return t * t * t;
        case AnimEasing::CubicOut:  return 1.0f - (float)pow(1.0f - t, 3.0f);
        case AnimEasing::CubicInOut:return t < 0.5f ? 4.0f * t * t * t : 1.0f - (float)pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
        case AnimEasing::SineIn:    return 1.0f - (float)cos(t * 3.14159f * 0.5f);
        case AnimEasing::SineOut:   return (float)sin(t * 3.14159f * 0.5f);
        case AnimEasing::SineInOut: return (float)(-(cos(3.14159f * t) - 1.0f) * 0.5f);
    }
    return t;
}

// ===========================================================================
// AnimationDoc implementation
// ===========================================================================

nlohmann::json AnimationDoc::toJson() const
{
    json j;
    j["uuid"] = uuid;
    j["name"] = name;
    j["type"] = type;
    j["duration"] = duration;
    j["fps"]      = fps;

    // Cinematic presentation: which camera to switch to and how the start /
    // end transitions behave.
    j["camera"] = { {"uuid", cameraUuid}, {"name", cameraName} };
    j["transition"] = {
        {"type", transitionType},
        {"duration", transitionDuration},
        {"easing", transitionEasing},
        {"fadeColor", { transitionFadeColor.x, transitionFadeColor.y, transitionFadeColor.z }}
    };
    j["end"] = {
        {"mode", endMode},
        {"fade", endFade},
        {"fadeColor", { endFadeColor.x, endFadeColor.y, endFadeColor.z }}
    };

    json tracksArr = json::array();
    for (const auto& t : tracks)
    {
        json tj;
        tj["objectUuid"] = t.objectUuid;
        tj["objectName"] = t.objectName;
        tj["property"]   = trackPropName(t.property);
        // UI widget tracks target one widget inside the object's .ui layout.
        if (animTrackPropertyIsUi(t.property))
        {
            tj["widgetId"]   = t.widgetId;
            tj["widgetName"] = t.widgetName;
        }

        json kfs = json::array();
        for (const auto& k : t.keyframes)
        {
            json kj;
            kj["time"]  = k.time;
            kj["value"] = { k.value.x, k.value.y, k.value.z };
            kj["easing"] = easingName(k.easing);
            kj["leftTangent"]  = { k.leftTangent.x, k.leftTangent.y, k.leftTangent.z };
            kj["rightTangent"] = { k.rightTangent.x, k.rightTangent.y, k.rightTangent.z };
            kfs.push_back(kj);
        }
        tj["keyframes"] = kfs;
        tracksArr.push_back(tj);
    }
    j["tracks"] = tracksArr;

    json evts = json::array();
    for (const auto& e : events)
    {
        json ej;
        ej["time"]         = e.time;
        ej["functionName"] = e.functionName;
        ej["params"]       = e.params;
        ej["objectUuid"]   = e.objectUuid;
        ej["objectName"]   = e.objectName;
        evts.push_back(ej);
    }
    j["events"] = evts;

    // Timed audio cues (fade in/out and cross-fade support).
    json audioArr = json::array();
    for (const auto& a : audioCues)
    {
        json aj;
        aj["time"]               = a.time;
        aj["audioUuid"]          = a.audioUuid;
        aj["audioName"]          = a.audioName;
        aj["audioFile"]          = a.audioFile;
        aj["volume"]             = a.volume;
        aj["loop"]               = a.loop;
        aj["fadeIn"]             = a.fadeIn;
        aj["fadeOut"]            = a.fadeOut;
        aj["crossFadeTargetUuid"] = a.crossFadeTargetUuid;
        aj["crossFadeTargetFile"] = a.crossFadeTargetFile;
        aj["crossFadeDuration"]  = a.crossFadeDuration;
        audioArr.push_back(aj);
    }
    j["audio"] = audioArr;

    return j;
}

void AnimationDoc::fromJson(const nlohmann::json& j)
{
    uuid = j.value("uuid", std::string());
    name = j.value("name", std::string("NewCinematic"));
    type = "scene";

    duration = j.value("duration", 5.0f);
    fps      = j.value("fps", 30.0f);

    cameraUuid.clear();
    cameraName.clear();
    transitionType = "cut";
    transitionDuration = 1.0f;
    transitionEasing = "Linear";
    transitionFadeColor = {0.0f, 0.0f, 0.0f};
    endMode = "pause";
    endFade = 0.0f;
    endFadeColor = {0.0f, 0.0f, 0.0f};

    if (j.contains("camera") && j["camera"].is_object())
    {
        cameraUuid = j["camera"].value("uuid", std::string());
        cameraName = j["camera"].value("name", std::string());
    }
    if (j.contains("transition") && j["transition"].is_object())
    {
        const auto &tr = j["transition"];
        transitionType = tr.value("type", std::string("cut"));
        transitionDuration = tr.value("duration", 1.0f);
        transitionEasing = tr.value("easing", std::string("Linear"));
        if (tr.contains("fadeColor") && tr["fadeColor"].is_array() && tr["fadeColor"].size() >= 3)
            transitionFadeColor = { tr["fadeColor"][0].get<float>(),
                                    tr["fadeColor"][1].get<float>(),
                                    tr["fadeColor"][2].get<float>() };
    }
    if (j.contains("end") && j["end"].is_object())
    {
        const auto &en = j["end"];
        endMode = en.value("mode", std::string("pause"));
        endFade = en.value("fade", 0.0f);
        if (en.contains("fadeColor") && en["fadeColor"].is_array() && en["fadeColor"].size() >= 3)
            endFadeColor = { en["fadeColor"][0].get<float>(),
                             en["fadeColor"][1].get<float>(),
                             en["fadeColor"][2].get<float>() };
    }

    tracks.clear();
    if (j.contains("tracks"))
    {
        for (const auto& tj : j["tracks"])
        {
            AnimTrack t;
            t.objectUuid = tj.value("objectUuid", std::string());
            t.objectName = tj.value("objectName", std::string());
            std::string propStr = tj.value("property", std::string("Position"));
            if (propStr == "Rotation")           t.property = AnimTrackProperty::Rotation;
            else if (propStr == "Scale")         t.property = AnimTrackProperty::Scale;
            else if (propStr == "LookAt")        t.property = AnimTrackProperty::LookAt;
            else if (propStr == "Event")         t.property = AnimTrackProperty::Event;
            else if (propStr == "UiX")           t.property = AnimTrackProperty::UiX;
            else if (propStr == "UiY")           t.property = AnimTrackProperty::UiY;
            else if (propStr == "UiScale")       t.property = AnimTrackProperty::UiScale;
            else if (propStr == "UiRotation")    t.property = AnimTrackProperty::UiRotation;
            else if (propStr == "UiOpacity")     t.property = AnimTrackProperty::UiOpacity;
            else if (propStr == "UiFrame")       t.property = AnimTrackProperty::UiFrame;
            else                                 t.property = AnimTrackProperty::Position;
            if (animTrackPropertyIsUi(t.property))
            {
                t.widgetId   = tj.value("widgetId", -1);
                t.widgetName = tj.value("widgetName", std::string());
            }

            if (tj.contains("keyframes"))
            {
                for (const auto& kj : tj["keyframes"])
                {
                    AnimKeyframe kf;
                    kf.time  = kj.value("time", 0.0f);
                    kf.easing = easingFromName(kj.value("easing", std::string("Linear")));
                    if (kj.contains("value") && kj["value"].is_array() && kj["value"].size() >= 3)
                        kf.value = { kj["value"][0].get<float>(), kj["value"][1].get<float>(), kj["value"][2].get<float>() };
                    if (kj.contains("leftTangent") && kj["leftTangent"].is_array() && kj["leftTangent"].size() >= 3)
                        kf.leftTangent = { kj["leftTangent"][0].get<float>(), kj["leftTangent"][1].get<float>(), kj["leftTangent"][2].get<float>() };
                    if (kj.contains("rightTangent") && kj["rightTangent"].is_array() && kj["rightTangent"].size() >= 3)
                        kf.rightTangent = { kj["rightTangent"][0].get<float>(), kj["rightTangent"][1].get<float>(), kj["rightTangent"][2].get<float>() };
                    t.keyframes.push_back(kf);
                }
            }
            tracks.push_back(t);
        }
    }

    events.clear();
    if (j.contains("events"))
    {
        for (const auto& ej : j["events"])
        {
            AnimEventKeyframe ev;
            ev.time         = ej.value("time", 0.0f);
            ev.functionName = ej.value("functionName", std::string());
            ev.params       = ej.value("params", std::string());
            ev.objectUuid   = ej.value("objectUuid", std::string());
            ev.objectName   = ej.value("objectName", std::string());
            events.push_back(ev);
        }
    }

    audioCues.clear();
    if (j.contains("audio") && j["audio"].is_array())
    {
        for (const auto& aj : j["audio"])
        {
            AnimAudioCue a;
            a.time                = aj.value("time", 0.0f);
            a.audioUuid           = aj.value("audioUuid", std::string());
            a.audioName           = aj.value("audioName", std::string());
            a.audioFile           = aj.value("audioFile", std::string());
            a.volume              = aj.value("volume", 1.0f);
            a.loop                = aj.value("loop", false);
            a.fadeIn              = aj.value("fadeIn", 0.0f);
            a.fadeOut             = aj.value("fadeOut", 0.0f);
            a.crossFadeTargetUuid = aj.value("crossFadeTargetUuid", std::string());
            a.crossFadeTargetFile = aj.value("crossFadeTargetFile", std::string());
            a.crossFadeDuration   = aj.value("crossFadeDuration", 0.0f);
            audioCues.push_back(a);
        }
    }

    dirty = false;
}

void AnimationDoc::addKeyframe(const std::string& objUuid, const std::string& objName,
                                AnimTrackProperty prop, float time, kVec3 value,
                                int widgetId, const std::string& widgetName)
{
    AnimTrack* track = findTrack(objUuid, prop, widgetId);
    if (!track)
    {
        AnimTrack t;
        t.objectUuid = objUuid;
        t.objectName = objName;
        t.property   = prop;
        t.widgetId   = widgetId;
        t.widgetName = widgetName;
        tracks.push_back(t);
        track = &tracks.back();
    }
    else if (!widgetName.empty() && track->widgetName.empty())
    {
        // Back-fill the display name when the track was created from a UUID.
        track->widgetName = widgetName;
    }

    for (auto& kf : track->keyframes)
    {
        if (std::abs(kf.time - time) < 0.001f)
        {
            kf.value = value;
            dirty = true;
            return;
        }
    }

    AnimKeyframe kf;
    kf.time  = time;
    kf.value = value;
    track->keyframes.push_back(kf);
    sortKeyframes();
    dirty = true;
}

void AnimationDoc::removeKeyframe(const std::string& objUuid, AnimTrackProperty prop, float time,
                                  int widgetId)
{
    AnimTrack* track = findTrack(objUuid, prop, widgetId);
    if (!track) return;

    track->keyframes.erase(
        std::remove_if(track->keyframes.begin(), track->keyframes.end(),
            [time](const AnimKeyframe& k) { return std::abs(k.time - time) < 0.001f; }),
        track->keyframes.end());
    dirty = true;
}

AnimTrack* AnimationDoc::findTrack(const std::string& objUuid, AnimTrackProperty prop, int widgetId)
{
    for (auto& t : tracks)
        if (t.objectUuid == objUuid && t.property == prop && t.widgetId == widgetId) return &t;
    return nullptr;
}

kVec3 AnimationDoc::evaluate(const std::string& objUuid, AnimTrackProperty prop, float time,
                             int widgetId) const
{
    for (const auto& t : tracks)
    {
        if (t.objectUuid != objUuid || t.property != prop || t.widgetId != widgetId) continue;
        if (t.keyframes.empty()) return kVec3(0);

        if (time <= t.keyframes.front().time) return t.keyframes.front().value;
        if (time >= t.keyframes.back().time)  return t.keyframes.back().value;

        for (size_t i = 0; i < t.keyframes.size() - 1; ++i)
        {
            const auto& a = t.keyframes[i];
            const auto& b = t.keyframes[i + 1];
            if (time >= a.time && time <= b.time)
            {
                float dt = (b.time - a.time);
                if (dt < 0.0001f) return a.value;
                float tNorm = applyEasing((time - a.time) / dt, a.easing);
                return lerp(a.value, b.value, tNorm);
            }
        }
    }
    return kVec3(0);
}

std::vector<std::string> AnimationDoc::getTrackObjects() const
{
    std::vector<std::string> result;
    for (const auto& t : tracks)
    {
        if (std::find(result.begin(), result.end(), t.objectUuid) == result.end())
            result.push_back(t.objectUuid);
    }
    return result;
}

void AnimationDoc::sortKeyframes()
{
    for (auto& t : tracks)
    {
        std::sort(t.keyframes.begin(), t.keyframes.end(),
            [](const AnimKeyframe& a, const AnimKeyframe& b) { return a.time < b.time; });
    }
}

// ===========================================================================
// Construction
// ===========================================================================

PanelAnimation::PanelAnimation(kGuiManager* setGui, Manager* setManager)
    : gui(setGui), manager(setManager)
{
    newDoc();
}

// ===========================================================================
// Isolated cinematic editing ("Edit Cinematic")
// ===========================================================================

void PanelAnimation::setCinematicEditing(bool enabled)
{
    // Idempotent: re-enabling while already editing must NOT overwrite the
    // snapshot taken when this edit session began.
    if (enabled == cinematicEditing)
        return;

    if (enabled)
    {
        // Game playback and isolated cinematic editing are mutually exclusive:
        // refuse to enter edit mode while the game is running.
        if (manager && manager->panelGame &&
            manager->panelGame->getPlayState() != GamePlayState::Stopped)
            return;

        // false->true: capture the real scene exactly once, before any isolated
        // cinematic edit happens, so every change can be reverted on exit.
        projectSavedBeforeEdit = manager ? manager->projectSaved : true;
        SceneStateSnapshot::capture(manager, sceneSnapshot);
        cinematicEditing = true;

        // Force the first preview pass so the scene matches the timeline again.
        lastPreviewTime = -1.0f;
    }
    else
    {
        // true->false: stop any cinematic preview playback, restore the saved
        // scene (discarding isolated edits) and roll the dirty flag back — the
        // same revert the Game panel performs when playback stops.
        isPlaying = false;
        SceneStateSnapshot::restore(manager, sceneSnapshot); // clears the snapshot
        if (manager)
        {
            manager->projectSaved = projectSavedBeforeEdit;
            manager->refreshWindowTitle();
        }
        cinematicEditing = false;
        lastPreviewTime  = -1.0f;
    }
}

std::string PanelAnimation::generateUuid()
{
    using namespace std::chrono;
    auto seed = (uint64_t)duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<uint64_t> dist;
    auto r1 = dist(rng), r2 = dist(rng);
    char buf[33];
    snprintf(buf, sizeof(buf), "%016llx%016llx", (unsigned long long)r1, (unsigned long long)r2);
    return std::string(buf);
}

void PanelAnimation::newDoc()
{
    doc       = AnimationDoc{};
    doc.uuid  = generateUuid();
    doc.name  = "NewCinematic";
    doc.type  = "scene";
    doc.dirty = false;
    filePath.clear();
    currentTime      = 0.0f;
    isPlaying        = false;
    selectedTrackIdx = -1;
    selectedKeyframeIdx = -1;
    activeTab        = 0;
    lastPreviewTime  = -1.0f;
}

// ===========================================================================
// File I/O
// ===========================================================================

void PanelAnimation::openFile(const std::string& path)
{
    loadDoc(path);
}

void PanelAnimation::loadDoc(const std::string& path)
{
    std::ifstream f(path);
    if (!f.is_open()) return;
    try
    {
        json j; f >> j;
        doc.fromJson(j);
        filePath = path;
        doc.dirty = false;
        currentTime      = 0.0f;
        isPlaying        = false;
        selectedTrackIdx = -1;
        selectedKeyframeIdx = -1;
        lastPreviewTime  = -1.0f;
    }
    catch (...) {}
}

void PanelAnimation::saveDoc()
{
    if (filePath.empty()) { saveDocAs(); return; }

    json j = doc.toJson();
    std::ofstream f(filePath);
    if (!f.is_open()) return;
    f << j.dump(4);
    doc.dirty = false;
}

bool PanelAnimation::saveTo(const std::string &path)
{
    if (path.empty()) return false;
    std::ofstream f(path);
    if (!f.is_open()) return false;
    f << doc.toJson().dump(4);
    f.close();
    filePath = path;
    doc.dirty = false;
    lastPreviewTime = -1.0f;
    return true;
}

void PanelAnimation::setPreviewPlaying(bool playing)
{
    if (playing && !cinematicEditing)
        setCinematicEditing(true);
    isPlaying = playing;
}

void PanelAnimation::setPreviewTime(float time)
{
    if (!cinematicEditing)
        setCinematicEditing(true);
    currentTime = std::max(0.0f, std::min(time, doc.duration));
    lastPreviewTime = -1.0f;
}

void SDLCALL PanelAnimation::saveAnimCallback(void* userdata,
                                               const char* const* filelist,
                                               int /*filter*/)
{
    if (!filelist || !*filelist) return;
    PanelAnimation* self = static_cast<PanelAnimation*>(userdata);

    std::string path = filelist[0];
    if (path.size() < 10 || path.substr(path.size() - 10) != ".cinematic")
        path += ".cinematic";

    self->filePath = path;
    self->saveDoc();
}

void PanelAnimation::saveDocAs()
{
    if (!manager->projectOpened) return;

    fs::path assetsDir = fs::path(manager->projectPath.c_str()) / "Assets" / "Animations";
    fs::create_directories(assetsDir);

    std::string defaultName = (doc.name.empty() ? "NewCinematic" : doc.name) + ".cinematic";

    SDL_DialogFileFilter filters[] = {
        { "Cinematic files", "cinematic" },
        { "All files",       "*"         }
    };

    SDL_ShowSaveFileDialog(
        saveAnimCallback,
        this,
        manager->getWindow()->getSdlWindow(),
        filters,
        SDL_arraysize(filters),
        (assetsDir / defaultName).string().c_str()
    );
}

// ===========================================================================
// Scene object helpers
// ===========================================================================

std::vector<kObject*> PanelAnimation::getSceneObjects() const
{
    std::vector<kObject*> result;
    kScene* scene = manager->getScene();
    if (!scene) return result;

    kObject* root = scene->getRootNode();
    if (!root) return result;

    std::function<void(kObject*)> collect = [&](kObject* obj) {
        result.push_back(obj);
        auto children = obj->getChildren();
        for (auto* child : children)
            collect(child);
    };

    auto rootChildren = root->getChildren();
    for (auto* child : rootChildren)
        collect(child);

    return result;
}

void PanelAnimation::promptAddObjectTrack()
{
    if (doc.type != "scene") return;

    // Do not call ImGui::OpenPopup() here: this runs from inside a tab item,
    // and BeginTabItem() pushes the tab ID onto the ID stack. A popup opened in
    // that scope can only be begun in that same scope, so queue the request and
    // let drawPopups() perform the OpenPopup()/BeginPopup() pair at the window
    // root scope instead.
    requestAddObjectTrack = true;
}

void PanelAnimation::promptAddUiTrack()
{
    if (doc.type != "scene") return;
    // Deferred for the same reason as promptAddObjectTrack().
    requestAddUiTrack = true;
}

kObject* PanelAnimation::findSceneObject(const std::string& uuid) const
{
    if (uuid.empty()) return nullptr;
    for (auto* obj : getSceneObjects())
        if (obj->getUuid() == uuid) return obj;
    return nullptr;
}

void PanelAnimation::addDefaultTracksForObject(kObject* obj)
{
    if (!obj) return;

    kString objUuid = obj->getUuid();
    kString objName = obj->getName().empty() ? objUuid : obj->getName();

    doc.addKeyframe(objUuid, objName, AnimTrackProperty::Position, currentTime, obj->getPosition());
    // Rotation tracks store Euler angles in degrees so values stay readable,
    // editable and unambiguous (a quaternion xyz alone has no recoverable w).
    doc.addKeyframe(objUuid, objName, AnimTrackProperty::Rotation, currentTime, obj->getRotationEuler());
    doc.addKeyframe(objUuid, objName, AnimTrackProperty::Scale,    currentTime, obj->getScale());
    // Cameras can also animate their look-at target (used by locked cameras).
    if (obj->getType() == NODE_TYPE_CAMERA)
        doc.addKeyframe(objUuid, objName, AnimTrackProperty::LookAt, currentTime,
                        static_cast<kCamera *>(obj)->getLookAt());
    doc.dirty = true;
    lastPreviewTime = -1.0f;

    // Auto-select the new Position track so "Set Key" is immediately usable.
    selectedTrackIdx    = -1;
    selectedKeyframeIdx = -1;
    for (int i = 0; i < (int)doc.tracks.size(); ++i)
    {
        if (doc.tracks[i].objectUuid == objUuid &&
            doc.tracks[i].property == AnimTrackProperty::Position)
        {
            selectedTrackIdx = i;
            break;
        }
    }
}

void PanelAnimation::addDefaultTracksForUiWidget(const kString& uiObjectUuid,
                                                 const kString& objectName,
                                                 const GuiWidget& widget,
                                                 bool includeFrame)
{
    if (uiObjectUuid.empty() || widget.id < 0) return;

    const std::string name = objectName.empty() ? std::string(uiObjectUuid) : std::string(objectName);
    const std::string widgetName = widget.name;

    // Seed one keyframe per channel at the cursor with the widget's authored
    // value so the track starts from what the layout already displays.
    doc.addKeyframe(uiObjectUuid, name, AnimTrackProperty::UiX,        currentTime,
                    kVec3(widget.x, 0.0f, 0.0f), widget.id, widgetName);
    doc.addKeyframe(uiObjectUuid, name, AnimTrackProperty::UiY,        currentTime,
                    kVec3(widget.y, 0.0f, 0.0f), widget.id, widgetName);
    doc.addKeyframe(uiObjectUuid, name, AnimTrackProperty::UiScale,    currentTime,
                    kVec3(widget.scale, 0.0f, 0.0f), widget.id, widgetName);
    doc.addKeyframe(uiObjectUuid, name, AnimTrackProperty::UiRotation, currentTime,
                    kVec3(widget.rotation, 0.0f, 0.0f), widget.id, widgetName);
    doc.addKeyframe(uiObjectUuid, name, AnimTrackProperty::UiOpacity,  currentTime,
                    kVec3(widget.opacity, 0.0f, 0.0f), widget.id, widgetName);
    // Flipbook frame track is opt-in (seeded with the widget's start frame) so
    // adding UI tracks does not pin an Image flipbook that should run on its own.
    if (includeFrame)
        doc.addKeyframe(uiObjectUuid, name, AnimTrackProperty::UiFrame, currentTime,
                        kVec3((float)widget.flipbookStartFrame, 0.0f, 0.0f), widget.id, widgetName);
    doc.dirty = true;
    lastPreviewTime = -1.0f;

    // Auto-select the X track so "Set Key" is immediately usable.
    selectedTrackIdx    = -1;
    selectedKeyframeIdx = -1;
    for (int i = 0; i < (int)doc.tracks.size(); ++i)
    {
        const auto& t = doc.tracks[i];
        if (t.objectUuid == uiObjectUuid && t.property == AnimTrackProperty::UiX &&
            t.widgetId == widget.id)
        {
            selectedTrackIdx = i;
            break;
        }
    }
}

std::shared_ptr<GuiLayout> PanelAnimation::findUiTrackLayout(const AnimTrack& track) const
{
    if (!manager || !animTrackPropertyIsUi(track.property) || track.widgetId < 0)
        return nullptr;
    const kString assetUuid = manager->getObjectUiAsset(track.objectUuid);
    if (assetUuid.empty()) return nullptr;
    return manager->getGuiLayoutForAsset(assetUuid);
}

bool PanelAnimation::collectPreviewUiOverrides(const kString& uiObjectUuid,
                                               GuiWidgetOverrideMap& out) const
{
    if (!cinematicEditing) return false;

    bool any = false;
    for (const auto& track : doc.tracks)
    {
        if (!animTrackPropertyIsUi(track.property)) continue;
        if (track.objectUuid != uiObjectUuid) continue;
        if (track.keyframes.empty()) continue;

        const int channel = animTrackUiChannel(track.property);
        if (channel < 0) continue;

        // UI channels store their scalar in value.x; sampled at the timeline
        // cursor so scrubbing and playback preview the animated values.
        const kVec3 v = doc.evaluate(track.objectUuid, track.property, currentTime, track.widgetId);
        guiApplyWidgetOverride(out, track.widgetId, channel, v.x);
        any = true;
    }
    return any;
}

void PanelAnimation::applyCinematicPreview(float time)
{
    if (!manager) return;

    // Index the scene once instead of walking it per track (this runs every
    // frame while playing or scrubbing).
    std::unordered_map<std::string, kObject*> objectsByUuid;
    for (auto* obj : getSceneObjects())
        objectsByUuid[obj->getUuid()] = obj;

    for (const auto& track : doc.tracks)
    {
        // UI tracks never touch the scene: they are sampled on demand by
        // collectPreviewUiOverrides() when the Game panel draws the layout.
        if (track.property == AnimTrackProperty::Event ||
            animTrackPropertyIsUi(track.property) ||
            track.keyframes.empty())
            continue;

        auto it = objectsByUuid.find(track.objectUuid);
        if (it == objectsByUuid.end() || !it->second) continue;
        kObject* obj = it->second;

        kVec3 v = doc.evaluate(track.objectUuid, track.property, time);
        switch (track.property)
        {
            case AnimTrackProperty::Position:
                obj->setPositionForced(v);
                break;
            case AnimTrackProperty::Rotation:
            {
                // Stored in degrees; glm::quat(vec3) expects radians.
                const float d2r = 3.14159265358979f / 180.0f;
                kVec3 rad(v.x * d2r, v.y * d2r, v.z * d2r);
                obj->setRotationForced(kQuat(rad));
                break;
            }
            case AnimTrackProperty::Scale:
                obj->setScaleForced(v);
                break;
            case AnimTrackProperty::LookAt:
                if (obj->getType() == NODE_TYPE_CAMERA)
                    static_cast<kCamera *>(obj)->setLookAt(v);
                break;
            default:
                break;
        }
    }
}

void PanelAnimation::setStatusMessage(const std::string& msg, double seconds)
{
    statusMessage      = msg;
    statusMessageUntil = ImGui::GetTime() + seconds;
}

// ===========================================================================
// Main draw
// ===========================================================================

void PanelAnimation::draw(bool& isOpened)
{
    if (!isOpened)
    {
        // Closing/hiding the panel ends any isolated edit session so its scene
        // snapshot is restored instead of leaking edits into the real scene.
        if (cinematicEditing)
            setCinematicEditing(false);
        wasOpened = false;
        return;
    }

    // Default to a wide, short strip placed along the bottom of the viewport,
    // matching the timeline layout of Unity / Unreal. ImGuiCond_FirstUseEver
    // preserves any saved docking/position, so the explicit position/size only
    // apply the first time the panel opens without a docked layout (e.g. in a
    // project whose workspace predates this panel). The default layout itself
    // (res/layout.ini) docks this window into the bottom strip.
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize({ vp->Size.x * 0.9f, 320.0f }, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(
        { vp->Pos.x + vp->Size.x * 0.05f,
          vp->Pos.y + vp->Size.y - 360.0f },
        ImGuiCond_FirstUseEver);

    // The panel shares the bottom dock node with the Console. Focusing on the
    // first frame it is (re)opened brings its dock tab to the front instead of
    // leaving the user looking at the Console tab that shares the node.
    if (!wasOpened)
        ImGui::SetNextWindowFocus();

    kString title = doc.dirty ? "Cinematic *" : "Cinematic";
    title += "###CinematicEditor";

    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (!ImGui::Begin(title.c_str(), &isOpened, wflags))
    {
        focused = false;
        ImGui::End();
        return;
    }

    focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    wasOpened = true;

    drawToolbar();
    ImGui::Separator();

    // Tab bar
    if (ImGui::BeginTabBar("##AnimEditTabs"))
    {
        if (ImGui::BeginTabItem("Dopesheet Editor"))
        {
            activeTab = 0;
            drawTimelineTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Graph Editor"))
        {
            activeTab = 1;
            drawGraphEditorTab();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    // Popups live at the window root ID scope so the IDs opened by the toolbar
    // buttons (inside a tab item) match the IDs begun here.
    drawPopups();

    ImGui::End();
}

// ===========================================================================
// Popups
// ===========================================================================

void PanelAnimation::drawPopups()
{
    // Flush deferred OpenPopup() requests queued by the toolbar buttons.
    if (requestAddObjectTrack)
    {
        requestAddObjectTrack = false;
        if (getSceneObjects().empty())
            ImGui::OpenPopup("##NoSceneObjects");
        else
            ImGui::OpenPopup("##AddObjectTrack");
    }
    if (requestAddUiTrack)
    {
        requestAddUiTrack = false;
        if (!manager || manager->getObjectUiAssets().empty())
            ImGui::OpenPopup("##NoUiObjects");
        else
            ImGui::OpenPopup("##AddUiTrack");
    }
    if (requestAddEventKeyframe)
    {
        requestAddEventKeyframe = false;
        ImGui::OpenPopup("##AddEventKeyframe");
    }
    if (requestAddAudioCue)
    {
        requestAddAudioCue = false;
        ImGui::OpenPopup("##AddAudioCue");
    }
    if (requestCinematicSettings)
    {
        requestCinematicSettings = false;
        ImGui::OpenPopup("##CinematicSettings");
    }

    if (ImGui::BeginPopup("##NoSceneObjects"))
    {
        ImGui::TextUnformatted("No scene objects available.");
        ImGui::TextDisabled("Open a scene first, or add a track using a custom UUID.");
        ImGui::Separator();
        if (ImGui::Button("OK"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##NoUiObjects"))
    {
        ImGui::TextUnformatted("No .ui objects in the scene.");
        ImGui::TextDisabled("Drop a .ui asset into the scene first, then animate its widgets.");
        ImGui::Separator();
        if (ImGui::Button("OK"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##AddUiTrack"))
    {
        ImGui::TextUnformatted("Select UI Object & Widget:");
        ImGui::Separator();

        // Resolve the scene objects that display a .ui layout.
        struct UiObjEntry { kObject* obj = nullptr; kString assetUuid; std::string name; };
        std::vector<UiObjEntry> uiObjs;
        if (manager)
        {
            for (const auto& kv : manager->getObjectUiAssets())
            {
                kObject* o = manager->findObjectByUuid(kv.first);
                if (!o) continue;
                UiObjEntry e;
                e.obj = o;
                e.assetUuid = kv.second;
                e.name = o->getName().empty() ? std::string(kv.first) : std::string(o->getName());
                uiObjs.push_back(e);
            }
        }

        if (uiObjs.empty())
        {
            ImGui::TextDisabled("(no UI objects in the scene)");
        }
        else
        {
            static int uiObjSel = 0;
            if (uiObjSel < 0 || uiObjSel >= (int)uiObjs.size())
                uiObjSel = 0;

            ImGui::SetNextItemWidth(320.0f);
            if (ImGui::BeginCombo("UI Object", uiObjs[uiObjSel].name.c_str()))
            {
                for (int i = 0; i < (int)uiObjs.size(); ++i)
                {
                    std::string label = uiObjs[i].name + "##uio" + std::to_string(i);
                    if (ImGui::Selectable(label.c_str(), uiObjSel == i))
                        uiObjSel = i;
                }
                ImGui::EndCombo();
            }

            static bool uiIncludeFrame = false;
            ImGui::Checkbox("Include Flipbook Frame (UiFrame)", &uiIncludeFrame);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Also create a UiFrame track keyed with the widget's flipbook start frame.\n"
                                  "Leave off for flipbooks that should keep running on their own clock.");

            std::shared_ptr<GuiLayout> layout =
                manager->getGuiLayoutForAsset(uiObjs[uiObjSel].assetUuid);
            if (!layout)
            {
                ImGui::TextDisabled("(layout not available)");
            }
            else
            {
                ImGui::TextUnformatted("Widget:");
                ImGui::BeginChild("##uiWidgetList", ImVec2(360.0f, 260.0f), true);
                std::function<void(int, int)> drawNode = [&](int widgetId, int depth)
                {
                    const GuiWidget* w = layout->findWidget(widgetId);
                    if (!w) return;
                    std::string label(depth * 2, ' ');
                    label += w->name + "  #" + std::to_string(w->id);
                    if (ImGui::Selectable(label.c_str()))
                    {
                        addDefaultTracksForUiWidget(uiObjs[uiObjSel].obj->getUuid(),
                                                    std::string(uiObjs[uiObjSel].name).c_str(), *w,
                                                    uiIncludeFrame);
                        ImGui::CloseCurrentPopup();
                    }
                    for (int cid : w->children)
                        drawNode(cid, depth + 1);
                };
                for (int rid : layout->rootIds())
                    drawNode(rid, 0);
                ImGui::EndChild();
            }
        }

        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##AddObjectTrack"))
    {
        ImGui::TextUnformatted("Select Object:");
        ImGui::Separator();

        auto objects = getSceneObjects();
        if (objects.empty())
            ImGui::TextDisabled("(scene is empty)");

        for (auto* obj : objects)
        {
            // UI objects own a .ui layout: their widgets are animated through
            // "Add UI Track" instead of the object's (unused) scene transform.
            if (manager && !manager->getObjectUiAsset(obj->getUuid()).empty())
                continue;
            kString objName = obj->getName().empty() ? obj->getUuid() : obj->getName();
            if (ImGui::Selectable(objName.c_str()))
            {
                addDefaultTracksForObject(obj);
                ImGui::CloseCurrentPopup();
            }
        }

        ImGui::Separator();
        ImGui::TextUnformatted("Or enter an object UUID:");

        static char uuidBuf[128] = "";
        ImGui::SetNextItemWidth(300.0f);
        ImGui::InputText("##CustomObjectUuid", uuidBuf, sizeof(uuidBuf));
        ImGui::SameLine();
        ImGui::BeginDisabled(uuidBuf[0] == '\0');
        if (ImGui::Button("Add"))
        {
            kObject* obj = findSceneObject(uuidBuf);
            if (obj)
            {
                addDefaultTracksForObject(obj);
            }
            else
            {
                // Track an object that is not (yet) in the scene: create empty
                // tracks that can be keyed manually.
                std::string uuid(uuidBuf);
                doc.addKeyframe(uuid, uuid, AnimTrackProperty::Position, currentTime, kVec3(0));
                doc.addKeyframe(uuid, uuid, AnimTrackProperty::Rotation, currentTime, kVec3(0));
                doc.addKeyframe(uuid, uuid, AnimTrackProperty::Scale,    currentTime, kVec3(1));
                doc.dirty = true;
            }
            uuidBuf[0] = '\0';
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();

        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##AddEventKeyframe"))
    {
        static char funcBuf[128] = "";
        static char paramsBuf[256] = "";

        ImGui::Text("Add Event Keyframe at %.2fs", currentTime);
        ImGui::Separator();

        // Target object whose scripts (or its parents'/children's scripts) are
        // searched for the function. "(all objects)" searches the whole scene.
        auto objects = getSceneObjects();
        static int evTarget = 0;
        if (evTarget < 0 || evTarget > (int)objects.size())
            evTarget = 0;
        std::string targetLabel = "(all objects)";
        if (evTarget > 0)
            targetLabel = objects[evTarget - 1]->getName().empty()
                        ? objects[evTarget - 1]->getUuid().c_str()
                        : objects[evTarget - 1]->getName();
        ImGui::SetNextItemWidth(280.0f);
        if (ImGui::BeginCombo("Target", targetLabel.c_str()))
        {
            if (ImGui::Selectable("(all objects)", evTarget == 0))
                evTarget = 0;
            for (int oi = 0; oi < (int)objects.size(); ++oi)
            {
                std::string nm = objects[oi]->getName().empty() ? objects[oi]->getUuid()
                                                                : objects[oi]->getName();
                if (ImGui::Selectable((nm + "##evt" + std::to_string(oi)).c_str(), evTarget == oi + 1))
                    evTarget = oi + 1;
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Function lookup order: target object, its parents, then its children.");

        ImGui::InputText("Function", funcBuf, sizeof(funcBuf));
        ImGui::InputText("Params (JSON)", paramsBuf, sizeof(paramsBuf));
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Optional single argument: a number, bool, string, [x,y,z] vector, or an object UUID/name.");

        ImGui::BeginDisabled(funcBuf[0] == '\0');
        if (ImGui::Button("Add"))
        {
            AnimEventKeyframe ev;
            ev.time         = currentTime;
            ev.functionName = funcBuf;
            ev.params       = paramsBuf;
            if (evTarget > 0 && evTarget <= (int)objects.size())
            {
                ev.objectUuid = objects[evTarget - 1]->getUuid();
                ev.objectName = objects[evTarget - 1]->getName().empty()
                              ? objects[evTarget - 1]->getUuid()
                              : objects[evTarget - 1]->getName();
            }

            // Re-keying the same function/target at the same time updates the
            // event instead of stacking duplicates.
            bool replaced = false;
            for (auto& existing : doc.events)
            {
                if (std::abs(existing.time - currentTime) < 0.001f &&
                    existing.functionName == ev.functionName &&
                    existing.objectUuid == ev.objectUuid)
                {
                    existing.params = ev.params;
                    replaced = true;
                    break;
                }
            }
            if (!replaced)
                doc.events.push_back(ev);

            doc.dirty = true;

            std::sort(doc.events.begin(), doc.events.end(),
                [](const AnimEventKeyframe& a, const AnimEventKeyframe& b) { return a.time < b.time; });

            funcBuf[0] = 0;
            paramsBuf[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            funcBuf[0] = 0;
            paramsBuf[0] = 0;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##AddAudioCue"))
    {
        ImGui::TextUnformatted("Cinematic Audio");
        ImGui::Separator();

        // Existing cues: time, clip and remove button.
        if (!doc.audioCues.empty())
        {
            ImGui::TextUnformatted("Cues:");
            int removeIdx = -1;
            ImGui::BeginChild("##AudioCueList", ImVec2(380.0f, 110.0f), true);
            for (int i = 0; i < (int)doc.audioCues.size(); ++i)
            {
                const AnimAudioCue &c = doc.audioCues[i];
                ImGui::PushID(i);
                std::string label = c.audioName.empty() ? c.audioUuid : c.audioName;
                ImGui::Text("%.2fs  %s", c.time, label.c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton("X"))
                    removeIdx = i;
                ImGui::PopID();
            }
            ImGui::EndChild();
            if (removeIdx >= 0)
            {
                doc.audioCues.erase(doc.audioCues.begin() + removeIdx);
                doc.dirty = true;
            }
        }
        ImGui::Separator();
        ImGui::Text("Add Cue at %.2fs", currentTime);

        std::vector<std::string> audioUuids = {""};
        std::vector<std::string> audioNames = {"(None)"};
        if (manager)
        {
            for (const auto &kv : manager->fileMap)
            {
                if (kv.second.type == "audio")
                {
                    audioUuids.push_back(kv.first);
                    audioNames.push_back(fs::path(kv.second.path).stem().string());
                }
            }
        }

        static int clipSel = 0;
        static int crossSel = 0;
        static float volume = 1.0f;
        static bool loop = false;
        static float fadeIn = 0.0f;
        static float fadeOut = 0.0f;
        static float crossDur = 0.0f;
        if (clipSel >= (int)audioUuids.size()) clipSel = 0;
        if (crossSel >= (int)audioUuids.size()) crossSel = 0;

        ImGui::SetNextItemWidth(300.0f);
        if (ImGui::BeginCombo("Audio Clip", audioNames[clipSel].c_str()))
        {
            for (int i = 0; i < (int)audioNames.size(); ++i)
            {
                if (ImGui::Selectable((audioNames[i] + "##ac" + std::to_string(i)).c_str(), clipSel == i))
                    clipSel = i;
            }
            ImGui::EndCombo();
        }

        ImGui::SetNextItemWidth(120.0f);
        ImGui::DragFloat("Volume", &volume, 0.01f, 0.0f, 4.0f, "%.2f");
        ImGui::SameLine();
        ImGui::Checkbox("Loop", &loop);

        ImGui::SetNextItemWidth(120.0f);
        ImGui::DragFloat("Fade In (s)", &fadeIn, 0.05f, 0.0f, 60.0f, "%.2f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120.0f);
        ImGui::DragFloat("Fade Out (s)", &fadeOut, 0.05f, 0.0f, 60.0f, "%.2f");

        ImGui::SetNextItemWidth(300.0f);
        if (ImGui::BeginCombo("Cross-fade To", audioNames[crossSel].c_str()))
        {
            for (int i = 0; i < (int)audioNames.size(); ++i)
            {
                if (ImGui::Selectable((audioNames[i] + "##cf" + std::to_string(i)).c_str(), crossSel == i))
                    crossSel = i;
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Clip to cross-fade into when the primary clip finishes (non-looping).");
        ImGui::SetNextItemWidth(120.0f);
        ImGui::DragFloat("Cross-fade (s)", &crossDur, 0.05f, 0.0f, 60.0f, "%.2f");

        ImGui::BeginDisabled(clipSel <= 0);
        if (ImGui::Button("Add", ImVec2(80, 0)))
        {
            AnimAudioCue cue;
            cue.time = currentTime;
            cue.audioUuid = audioUuids[clipSel];
            cue.audioName = audioNames[clipSel];
            cue.audioFile = animationProjectRelativePath(
                manager, manager ? manager->resolveAudioAssetPath(cue.audioUuid).string() : std::string());
            cue.volume = volume;
            cue.loop = loop;
            cue.fadeIn = std::max(0.0f, fadeIn);
            cue.fadeOut = std::max(0.0f, fadeOut);
            if (crossSel > 0)
            {
                cue.crossFadeTargetUuid = audioUuids[crossSel];
                cue.crossFadeTargetFile = animationProjectRelativePath(
                    manager, manager ? manager->resolveAudioAssetPath(cue.crossFadeTargetUuid).string()
                                     : std::string());
                cue.crossFadeDuration = std::max(0.0f, crossDur);
            }
            doc.audioCues.push_back(cue);
            std::sort(doc.audioCues.begin(), doc.audioCues.end(),
                      [](const AnimAudioCue &a, const AnimAudioCue &b) { return a.time < b.time; });
            doc.dirty = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(80, 0)))
            ImGui::CloseCurrentPopup();

        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##CinematicSettings"))
    {
        ImGui::TextUnformatted("Camera, Transition & End");
        ImGui::Separator();

        auto objects = getSceneObjects();
        std::vector<kCamera *> cams;
        for (auto *o : objects)
            if (o && o->getType() == NODE_TYPE_CAMERA)
                cams.push_back(static_cast<kCamera *>(o));

        std::string camLabel = "(keep game camera)";
        if (!doc.cameraUuid.empty())
            camLabel = doc.cameraName.empty() ? doc.cameraUuid : doc.cameraName;
        ImGui::SetNextItemWidth(260.0f);
        if (ImGui::BeginCombo("Cinematic Camera", camLabel.c_str()))
        {
            if (ImGui::Selectable("(keep game camera)", doc.cameraUuid.empty()))
            {
                doc.cameraUuid.clear();
                doc.cameraName.clear();
                doc.dirty = true;
            }
            for (kCamera *c : cams)
            {
                std::string nm = c->getName().empty() ? c->getUuid() : c->getName();
                if (ImGui::Selectable((nm + "##cam" + c->getUuid()).c_str(), c->getUuid() == doc.cameraUuid))
                {
                    doc.cameraUuid = c->getUuid();
                    doc.cameraName = nm;
                    doc.dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Camera object the cinematic switches to. Animate its Position/Rotation/LookAt tracks for the shot.");

        static const char *kTransitions[] = { "Cut", "Fade", "Blend", "Fade + Blend" };
        int transIdx = 0;
        if (doc.transitionType == "fade") transIdx = 1;
        else if (doc.transitionType == "blend") transIdx = 2;
        else if (doc.transitionType == "fade_blend") transIdx = 3;
        ImGui::SetNextItemWidth(180.0f);
        if (ImGui::Combo("Start Transition", &transIdx, kTransitions, IM_ARRAYSIZE(kTransitions)))
        {
            doc.transitionType = (transIdx == 1) ? "fade" : (transIdx == 2) ? "blend" :
                                 (transIdx == 3) ? "fade_blend" : "cut";
            doc.dirty = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Cut = instant switch. Fade = fade to colour, switch, fade in. Blend = POV interpolation. Fade + Blend = both.");
        if (transIdx != 0)
        {
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::DragFloat("Transition Duration", &doc.transitionDuration, 0.05f, 0.05f, 30.0f, "%.2fs"))
                doc.dirty = true;

            static const char *kEasings[] = { "Linear", "Ease In", "Ease Out", "Ease In/Out",
                                              "Cubic In", "Cubic Out", "Cubic In/Out",
                                              "Sine In", "Sine Out", "Sine In/Out" };
            int eIdx = 0;
            for (int i = 0; i < IM_ARRAYSIZE(kEasings); ++i)
                if (doc.transitionEasing == kEasings[i]) { eIdx = i; break; }
            ImGui::SetNextItemWidth(140.0f);
            if (ImGui::Combo("Blend Easing", &eIdx, kEasings, IM_ARRAYSIZE(kEasings)))
            {
                doc.transitionEasing = kEasings[eIdx];
                doc.dirty = true;
            }
            if (transIdx == 1 || transIdx == 3)
            {
                float col[3] = { doc.transitionFadeColor.x, doc.transitionFadeColor.y, doc.transitionFadeColor.z };
                if (ImGui::ColorEdit3("Start Fade Color", col))
                {
                    doc.transitionFadeColor = { col[0], col[1], col[2] };
                    doc.dirty = true;
                }
            }
        }

        ImGui::Separator();
        static const char *kEndModes[] = { "Hold final frame (stay paused)", "End & return to game camera" };
        int endIdx = (doc.endMode == "return") ? 1 : 0;
        ImGui::SetNextItemWidth(260.0f);
        if (ImGui::Combo("When Cinematic Ends", &endIdx, kEndModes, IM_ARRAYSIZE(kEndModes)))
        {
            doc.endMode = (endIdx == 1) ? "return" : "pause";
            doc.dirty = true;
        }
        if (endIdx == 1)
        {
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::DragFloat("Return Fade", &doc.endFade, 0.05f, 0.0f, 10.0f, "%.2fs"))
                doc.dirty = true;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("0 = cut straight back to the game camera.");
            float col[3] = { doc.endFadeColor.x, doc.endFadeColor.y, doc.endFadeColor.z };
            if (ImGui::ColorEdit3("Return Fade Color", col))
            {
                doc.endFadeColor = { col[0], col[1], col[2] };
                doc.dirty = true;
            }
        }

        ImGui::Separator();
        ImGui::TextWrapped("Blend interpolates the POV from the current game camera to the cinematic camera's first pose. "
                           "Fade goes through the fade colour before switching. LookAt records the camera's look-at target.");
        ImGui::EndPopup();
    }
}

// ===========================================================================
// Toolbar
// ===========================================================================

void PanelAnimation::drawToolbar()
{
    bool hasProject = manager->projectOpened;

    ImGui::BeginDisabled(!hasProject);
    if (ImGui::Button("New"))
    {
        newDoc();
    }
    ImGui::SameLine();

    if (ImGui::Button("Open") && hasProject)
    {
        fs::path animDir = fs::path(manager->projectPath.c_str()) / "Assets" / "Animations";
        if (!fs::exists(animDir))
            fs::create_directories(animDir);

        SDL_DialogFileFilter filters[] = {
            { "Cinematic files", "cinematic" },
            { "All files",       "*"         }
        };

        SDL_ShowOpenFileDialog(
            [](void* userdata, const char* const* filelist, int) {
                if (!filelist || !*filelist) return;
                auto* self = static_cast<PanelAnimation*>(userdata);
                self->openFile(filelist[0]);
            },
            this,
            manager->getWindow()->getSdlWindow(),
            filters,
            SDL_arraysize(filters),
            animDir.string().c_str(),
            false
        );
    }
    ImGui::SameLine();

    if (ImGui::Button("Save") && hasProject)
        saveDoc();
    ImGui::SameLine();

    if (ImGui::Button("Save As...") && hasProject)
        saveDocAs();

    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();
    if (ImGui::Button("Cinematic Settings..."))
        requestCinematicSettings = true;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Camera, start transition (cut / fade / blend) and end behavior");

    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    // Isolated edit mode. While enabled the cinematic preview is sandboxed:
    // enabling captured the scene, so disabling restores it. Disabled while the
    // Game panel is running (game playback forces this mode off).
    bool gameRunning = manager->panelGame &&
                       manager->panelGame->getPlayState() != GamePlayState::Stopped;
    ImGui::BeginDisabled(gameRunning);
    bool editing = cinematicEditing;
    if (ImGui::Checkbox("Edit Cinematic", &editing))
        setCinematicEditing(editing);
    ImGui::EndDisabled();

    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    // A document always exists (newDoc() creates one), so the name is always
    // editable even before the first save.
    char nameBuf[128];
    strncpy_s(nameBuf, doc.name.c_str(), sizeof(nameBuf));
    ImGui::SetNextItemWidth(140.f);
    if (ImGui::InputText("##AnimName", nameBuf, sizeof(nameBuf)))
    {
        doc.name = nameBuf;
        doc.dirty = true;
    }
    ImGui::SameLine();

    ImGui::TextColored({0.3f, 1.0f, 0.5f, 1.0f}, "Cinematic");

    ImGui::EndDisabled();
}

// ===========================================================================
// Dopesheet Tab
// ===========================================================================

float PanelAnimation::timeToScreen(float time, float originX, float width) const
{
    float pixelsPerSec = 100.0f * timelineZoom;
    return originX + (time - timelineScroll) * pixelsPerSec;
}

float PanelAnimation::screenToTime(float screenX, float originX, float width) const
{
    float pixelsPerSec = 100.0f * timelineZoom;
    return (screenX - originX) / pixelsPerSec + timelineScroll;
}

void PanelAnimation::drawTimelineTab()
{
    ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x < 10 || avail.y < 10) return;

    float headerH = TIMELINE_HEADER_H;
    float labelW  = TRACK_LABEL_W;

    // Cinematic timeline (always editable: the panel always owns a document,
    // a brand-new one included, so the toolbar must stay reachable).
    ImGui::SetNextItemWidth(80.f);
    ImGui::DragFloat("Duration", &doc.duration, 0.1f, 0.5f, 120.0f, "%.1fs");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(60.f);
    ImGui::DragFloat("FPS", &doc.fps, 1.0f, 1.0f, 120.0f, "%.0f");
    ImGui::SameLine();

    // Playback only runs inside isolated edit mode so a cinematic preview can
    // never leak into the real scene. Pressing Play first ensures the mode is on
    // (capturing the scene snapshot on first entry) and then starts playback.
    ImGui::BeginDisabled(!cinematicEditing);
    if (ImGui::Button(isPlaying ? "|| Pause" : "> Play"))
    {
        if (!cinematicEditing)
            setCinematicEditing(true);
        isPlaying = !isPlaying;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Stop"))
    {
        isPlaying = false;
        currentTime = 0.0f;
    }
    ImGui::SameLine();
    ImGui::Checkbox("Loop", &loopPlayback);
    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    char timeBuf[32];
    snprintf(timeBuf, sizeof(timeBuf), "Time: %.2fs", currentTime);
    ImGui::TextUnformatted(timeBuf);

    if (!statusMessage.empty() && ImGui::GetTime() < statusMessageUntil)
    {
        ImGui::SameLine();
        ImGui::TextColored({1.0f, 0.85f, 0.30f, 1.0f}, "| %s", statusMessage.c_str());
    }

    // Second row: track filters and editing actions. Splitting these keeps the
    // action buttons inside the panel even when the window is narrow (they used
    // to be clipped off the right edge of a single, very long row).
    ImGui::Checkbox("Pos", &showPositionTracks); ImGui::SameLine();
    ImGui::Checkbox("Rot", &showRotationTracks); ImGui::SameLine();
    ImGui::Checkbox("Scl", &showScaleTracks);    ImGui::SameLine();
    ImGui::Checkbox("LA",  &showLookAtTracks);   ImGui::SameLine();
    ImGui::Checkbox("Evt", &showEventTracks);    ImGui::SameLine();
    ImGui::Checkbox("UI",  &showUiTracks);       ImGui::SameLine();
    ImGui::Checkbox("Aud", &showAudioTracks);

    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    if (ImGui::Button("+ Add Object Track"))
        promptAddObjectTrack();
    ImGui::SameLine();
    if (ImGui::Button("+ Add UI Track"))
        promptAddUiTrack();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Animate a widget of a .ui layout displayed by a scene object");
    ImGui::SameLine();
    if (ImGui::Button("+ Add Event"))
        requestAddEventKeyframe = true; // deferred: see drawPopups()
    ImGui::SameLine();
    if (ImGui::Button("+ Add Audio"))
        requestAddAudioCue = true; // deferred: see drawPopups()
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Play an audio clip at the timeline cursor with optional fade in/out and cross-fade");
    ImGui::SameLine();
    if (ImGui::Button("Set Key"))
        addKeyframeAtCursor();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Set Key (K): keys the selected track, or the object selected in the Hierarchy");
    ImGui::SameLine();
    if (ImGui::Button("Delete Key"))
        deleteSelectedKeyframe();

    ImGui::Separator();

    // Timeline canvas area: use whatever vertical space is left after the
    // toolbar so the canvas never overflows the panel.
    ImVec2 canvasTL = ImGui::GetCursorScreenPos();
    ImVec2 canvasAvail = ImGui::GetContentRegionAvail();
    ImVec2 canvasSize = { canvasAvail.x, canvasAvail.y };
    if (canvasSize.x < labelW + 10 || canvasSize.y < headerH + TRACK_ROW_H) return;

    // Left part is the track-label column; keyframes/cursor are laid out in the
    // remaining space to its right.
    float timeX = canvasTL.x + labelW;
    float timeW = canvasSize.x - labelW;

    std::vector<int> visibleTrackIndices;
    for (int i = 0; i < (int)doc.tracks.size(); ++i)
    {
        const auto& t = doc.tracks[i];
        if (t.property == AnimTrackProperty::Position && !showPositionTracks) continue;
        if (t.property == AnimTrackProperty::Rotation && !showRotationTracks) continue;
        if (t.property == AnimTrackProperty::Scale && !showScaleTracks) continue;
        if (t.property == AnimTrackProperty::LookAt && !showLookAtTracks) continue;
        if (t.property == AnimTrackProperty::Event && !showEventTracks) continue;
        if (animTrackPropertyIsUi(t.property) && !showUiTracks) continue;
        visibleTrackIndices.push_back(i);
    }

    if (showEventTracks && !doc.events.empty())
    {
        if (std::find(visibleTrackIndices.begin(), visibleTrackIndices.end(), -1) == visibleTrackIndices.end())
            visibleTrackIndices.push_back(-1);
    }
    if (showAudioTracks && !doc.audioCues.empty())
    {
        if (std::find(visibleTrackIndices.begin(), visibleTrackIndices.end(), -2) == visibleTrackIndices.end())
            visibleTrackIndices.push_back(-2);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(canvasTL, canvasTL + canvasSize, true);

    dl->AddRectFilled(canvasTL, canvasTL + canvasSize, IM_COL32(28, 28, 28, 255));

    // Track label column background
    dl->AddRectFilled(canvasTL, { timeX, canvasTL.y + canvasSize.y }, IM_COL32(30, 30, 30, 255));
    dl->AddLine({ timeX, canvasTL.y }, { timeX, canvasTL.y + canvasSize.y }, IM_COL32(60, 60, 60, 255));

    // Time ruler
    {
        ImVec2 rulerTL = canvasTL;
        ImVec2 rulerBR = { canvasTL.x + canvasSize.x, canvasTL.y + headerH };
        dl->AddRectFilled(rulerTL, rulerBR, IM_COL32(40, 40, 40, 255));
        dl->AddText({ rulerTL.x + 4, rulerTL.y + 4 }, IM_COL32(160, 160, 160, 255), "Track");

        float pixelsPerSec = 100.0f * timelineZoom;
        float startTime = (float)floor(timelineScroll / 0.5) * 0.5f;
        float endTime = timelineScroll + timeW / pixelsPerSec + 0.5f;

        for (float t = startTime; t <= endTime; t += 0.5f)
        {
            float x = timeToScreen(t, timeX, timeW);
            if (x < timeX || x > rulerBR.x) continue;
            bool isSec = (std::abs(t - (float)round(t)) < 0.01f);

            if (isSec)
            {
                dl->AddLine({ x, rulerTL.y }, { x, rulerBR.y }, IM_COL32(80, 80, 80, 255));
                char label[32];
                snprintf(label, sizeof(label), "%.0fs", t);
                ImVec2 textSize = ImGui::CalcTextSize(label);
                dl->AddText({ x - textSize.x * 0.5f, rulerTL.y + 2 }, IM_COL32(180, 180, 180, 255), label);
            }
            else
            {
                dl->AddLine({ x, rulerBR.y - 6 }, { x, rulerBR.y }, IM_COL32(60, 60, 60, 255));
            }
        }

        float fps = doc.fps > 1.0f ? doc.fps : 30.0f;
        float frameStep = 1.0f / fps;
        for (float t = startTime; t <= endTime; t += frameStep)
        {
            float x = timeToScreen(t, timeX, timeW);
            if (x < timeX || x > rulerBR.x) continue;
            dl->AddLine({ x, rulerBR.y - 3 }, { x, rulerBR.y }, IM_COL32(50, 50, 50, 255));
        }
    }

    // Track rows
    float rowY = canvasTL.y + headerH;
    for (size_t vi = 0; vi < visibleTrackIndices.size(); ++vi)
    {
        int ti = visibleTrackIndices[vi];
        ImVec2 rowTL = { canvasTL.x, rowY };
        ImVec2 rowBR = { canvasTL.x + canvasSize.x, rowY + TRACK_ROW_H };

        if (vi % 2 == 0)
            dl->AddRectFilled(rowTL, rowBR, IM_COL32(35, 35, 35, 255));

        // Selected row highlight also covers the label column.
        if (ti >= 0 && ti == selectedTrackIdx)
            dl->AddRectFilled(rowTL, rowBR, IM_COL32(70, 110, 170, 70));

        if (ti >= 0)
        {
            const auto& track = doc.tracks[ti];
            std::string label = trackDisplayLabel(track);
            dl->AddText({ rowTL.x + 4, rowTL.y + 4 }, IM_COL32(200, 200, 200, 255), label.c_str());

            ImU32 col = trackColor(track.property);
            for (int ki = 0; ki < (int)track.keyframes.size(); ++ki)
            {
                const auto& kf = track.keyframes[ki];
                float kx = timeToScreen(kf.time, timeX, timeW);
                float ky = rowTL.y + TRACK_ROW_H * 0.5f;

                bool isSelected = (ti == selectedTrackIdx && ki == selectedKeyframeIdx);
                drawKeyframeDiamond(dl, { kx, ky }, isSelected, col);

                if (ki > 0)
                {
                    float prevX = timeToScreen(track.keyframes[ki - 1].time, timeX, timeW);
                    dl->AddLine({ prevX, ky }, { kx, ky }, IM_COL32(100, 100, 100, 150), 1.0f);
                }
            }
        }
        else if (ti == -1)
        {
            dl->AddText({ rowTL.x + 4, rowTL.y + 4 }, IM_COL32(255, 150, 150, 255), "Events");

            for (size_t ei = 0; ei < doc.events.size(); ++ei)
            {
                const auto& ev = doc.events[ei];
                float ex = timeToScreen(ev.time, timeX, timeW);
                float ey = rowTL.y + TRACK_ROW_H * 0.5f;

                dl->AddTriangleFilled({ ex, ey - 5 }, { ex - 5, ey + 5 }, { ex + 5, ey + 5 }, IM_COL32(255, 80, 80, 220));
                dl->AddText({ ex + 7, ey - 6 }, IM_COL32(255, 150, 150, 200), ev.functionName.c_str());
            }
        }
        else
        {
            dl->AddText({ rowTL.x + 4, rowTL.y + 4 }, IM_COL32(150, 220, 255, 255), "Audio");

            for (const auto& cue : doc.audioCues)
            {
                float ax = timeToScreen(cue.time, timeX, timeW);
                float ay = rowTL.y + TRACK_ROW_H * 0.5f;
                dl->AddRectFilled({ ax, ay - 6 }, { ax + 10, ay + 6 }, IM_COL32(80, 200, 255, 230));
                std::string label = cue.audioName.empty() ? cue.audioUuid : cue.audioName;
                dl->AddText({ ax + 14, ay - 7 }, IM_COL32(170, 225, 255, 220), label.c_str());
            }
        }

        rowY += TRACK_ROW_H;
    }

    // Playback cursor
    float cursorX = timeToScreen(currentTime, timeX, timeW);
    drawPlaybackCursor(dl, cursorX, canvasTL.y, canvasSize.y);

    // Interaction
    ImGui::SetCursorScreenPos(canvasTL);
    ImGui::InvisibleButton("##timelineCanvas", canvasSize,
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);

    bool hovered = ImGui::IsItemHovered();
    ImVec2 mouse = ImGui::GetIO().MousePos;

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        bool hitKeyframe = false;

        // Keyframe hit-test (timeline side only).
        if (mouse.x >= timeX)
        {
            for (size_t vi = 0; vi < visibleTrackIndices.size() && !hitKeyframe; ++vi)
            {
                int ti = visibleTrackIndices[vi];
                if (ti < 0) continue;
                const auto& track = doc.tracks[ti];
                for (int ki = 0; ki < (int)track.keyframes.size(); ++ki)
                {
                    const auto& kf = track.keyframes[ki];
                    float kx = timeToScreen(kf.time, timeX, timeW);
                    float ky = canvasTL.y + headerH + vi * TRACK_ROW_H + TRACK_ROW_H * 0.5f;
                    float dx = mouse.x - kx, dy = mouse.y - ky;
                    if (dx * dx + dy * dy <= KEYFRAME_HIT_R * KEYFRAME_HIT_R)
                    {
                        selectedTrackIdx   = ti;
                        selectedKeyframeIdx = ki;
                        currentTime        = kf.time;
                        hitKeyframe = true;
                        break;
                    }
                }
            }
        }

        // Event marker hit-test, restricted to the event row.
        if (!hitKeyframe && showEventTracks && !doc.events.empty())
        {
            int eventRowIdx = -1;
            for (size_t vi = 0; vi < visibleTrackIndices.size(); ++vi)
                if (visibleTrackIndices[vi] == -1) { eventRowIdx = (int)vi; break; }

            if (eventRowIdx >= 0)
            {
                float ey = canvasTL.y + headerH + eventRowIdx * TRACK_ROW_H + TRACK_ROW_H * 0.5f;
                if (std::abs(mouse.y - ey) <= TRACK_ROW_H * 0.5f)
                {
                    for (const auto& ev : doc.events)
                    {
                        float ex = timeToScreen(ev.time, timeX, timeW);
                        if (std::abs(mouse.x - ex) < 8.0f)
                        {
                            currentTime = ev.time;
                            hitKeyframe = true;
                            break;
                        }
                    }
                }
            }
        }

        if (!hitKeyframe)
        {
            // Select the track row under the cursor. Clicking the label column
            // selects without moving the playhead; clicking the timeline side
            // also scrubs. Clicking the ruler or empty space keeps the current
            // selection so "Set Key" keeps working after scrubbing.
            float relY = mouse.y - (canvasTL.y + headerH);
            int rowIdx = (int)floorf(relY / TRACK_ROW_H);
            bool overRow = (relY >= 0.0f && rowIdx >= 0 &&
                            rowIdx < (int)visibleTrackIndices.size());

            if (overRow)
            {
                int ti = visibleTrackIndices[rowIdx];
                selectedTrackIdx    = (ti >= 0) ? ti : -1;
                selectedKeyframeIdx = -1;
            }

            if (mouse.x >= timeX)
            {
                currentTime = screenToTime(mouse.x, timeX, timeW);
                currentTime = std::max(0.0f, std::min(currentTime, doc.duration));
                isDraggingTime = true;

                // Scrubbing poses the scene, which is isolated cinematic editing
                // territory: enter it on demand (Play does the same).
                if (!cinematicEditing)
                    setCinematicEditing(true);
            }
        }
    }

    if (isDraggingTime && ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        currentTime = screenToTime(mouse.x, timeX, timeW);
        currentTime = std::max(0.0f, std::min(currentTime, doc.duration));
    }

    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        isDraggingTime = false;

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
    {
        if (selectedTrackIdx >= 0 && selectedKeyframeIdx >= 0)
            ImGui::OpenPopup("##KeyframeCtxMenu");
    }

    if (ImGui::BeginPopup("##KeyframeCtxMenu"))
    {
        if (selectedTrackIdx >= 0 && selectedTrackIdx < (int)doc.tracks.size())
        {
            auto& track = doc.tracks[selectedTrackIdx];
            if (selectedKeyframeIdx >= 0 && selectedKeyframeIdx < (int)track.keyframes.size())
            {
                auto& kf = track.keyframes[selectedKeyframeIdx];

                ImGui::Text("Keyframe at %.2fs", kf.time);
                ImGui::Separator();

                if (animTrackPropertyIsUi(track.property))
                {
                    // UI channels are scalar: the value lives in value.x.
                    ImGui::DragFloat("Value", &kf.value.x, 0.05f);
                    if (ImGui::IsItemDeactivatedAfterEdit()) doc.dirty = true;
                }
                else
                {
                    ImGui::DragFloat3("Value", &kf.value.x, 0.05f);
                    if (ImGui::IsItemDeactivatedAfterEdit()) doc.dirty = true;
                }

                const char* easingItems[] = {
                    "Linear", "Step", "Ease In", "Ease Out", "Ease In/Out",
                    "Cubic In", "Cubic Out", "Cubic In/Out",
                    "Sine In", "Sine Out", "Sine In/Out"
                };
                int easingIdx = (int)kf.easing;
                if (ImGui::Combo("Easing", &easingIdx, easingItems, IM_ARRAYSIZE(easingItems)))
                {
                    kf.easing = (AnimEasing)easingIdx;
                    doc.dirty = true;
                }

                ImGui::Separator();
                if (ImGui::MenuItem("Delete Keyframe"))
                    deleteSelectedKeyframe();
            }
        }
        ImGui::EndPopup();
    }

    if (hovered && ImGui::GetIO().MouseWheel != 0.0f)
    {
        timelineZoom = std::max(0.1f, std::min(10.0f, timelineZoom + ImGui::GetIO().MouseWheel * 0.1f));
    }

    if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle))
    {
        timelineScroll -= ImGui::GetIO().MouseDelta.x / (100.0f * timelineZoom);
        timelineScroll = std::max(0.0f, timelineScroll);
    }

    if (ImGui::IsWindowFocused() && ImGui::IsKeyPressed(ImGuiKey_Delete))
        deleteSelectedKeyframe();

    // Keyboard shortcut for "Set Key" (skipped while typing in a text field).
    if (ImGui::IsWindowFocused() && !ImGui::GetIO().WantTextInput &&
        ImGui::IsKeyPressed(ImGuiKey_K))
        addKeyframeAtCursor();

    if (isPlaying)
    {
        float dt = ImGui::GetIO().DeltaTime;
        currentTime += dt;
        if (currentTime >= doc.duration)
        {
            if (loopPlayback)
                currentTime = 0.0f;
            else
            {
                currentTime = doc.duration;
                isPlaying = false;
            }
        }
    }

    // Push the evaluated pose into the scene so scrubbing and playback are
    // visible. Only done when the time actually changed (or while playing) so a
    // gizmo edit is not immediately overwritten by the curve values.
    if (cinematicEditing || isPlaying)
    {
        if (isPlaying || std::abs(currentTime - lastPreviewTime) > 0.0001f)
        {
            applyCinematicPreview(currentTime);
            lastPreviewTime = currentTime;
        }
    }

    dl->PopClipRect();
}

void PanelAnimation::drawKeyframeDiamond(ImDrawList* dl, ImVec2 center, bool selected, ImU32 color)
{
    float r = KEYFRAME_RADIUS;
    dl->AddTriangleFilled(
        { center.x, center.y - r },
        { center.x - r, center.y },
        { center.x + r, center.y },
        color);
    dl->AddTriangleFilled(
        { center.x, center.y + r },
        { center.x - r, center.y },
        { center.x + r, center.y },
        color);

    if (selected)
        dl->AddCircle(center, r + 2, IM_COL32(255, 255, 100, 255), 0, 2.0f);
}

void PanelAnimation::drawPlaybackCursor(ImDrawList* dl, float cursorX, float topY, float height)
{
    // The draw list clip rect already trims the cursor at the canvas bounds.
    dl->AddLine({ cursorX, topY }, { cursorX, topY + height },
                IM_COL32(255, 100, 50, 200), 2.0f);
    dl->AddTriangleFilled(
        { cursorX, topY + 8 },
        { cursorX - 6, topY },
        { cursorX + 6, topY },
        IM_COL32(255, 100, 50, 220));
}

void PanelAnimation::addKeyframeAtCursor()
{
    // Nothing selected in the timeline: fall back to the object selected in the
    // Hierarchy, which is the usual "Set Key" workflow (move object, set key).
    if (selectedTrackIdx < 0 || selectedTrackIdx >= (int)doc.tracks.size())
    {
        kObject* obj = manager ? manager->getActiveSelectedObject() : nullptr;
        if (!obj)
        {
            setStatusMessage("Set Key: select a track row or a scene object first");
            return;
        }

        std::string objName = obj->getName().empty() ? obj->getUuid() : obj->getName();
        addDefaultTracksForObject(obj);

        char msg[256];
        snprintf(msg, sizeof(msg), "Set Key: %s Position/Rotation/Scale @ %.2fs",
                 objName.c_str(), currentTime);
        setStatusMessage(msg);
        return;
    }

    // Copy what is needed: addKeyframe() below may reallocate doc.tracks.
    const std::string objUuid   = doc.tracks[selectedTrackIdx].objectUuid;
    const std::string objName   = doc.tracks[selectedTrackIdx].objectName;
    const AnimTrackProperty prop = doc.tracks[selectedTrackIdx].property;
    const int widgetId          = doc.tracks[selectedTrackIdx].widgetId;
    const std::string widgetName = doc.tracks[selectedTrackIdx].widgetName;
    if (prop == AnimTrackProperty::Event)
    {
        setStatusMessage("Set Key: the Events track cannot hold transform keys");
        return;
    }

    if (animTrackPropertyIsUi(prop))
    {
        // Sample the previewed value when the track already has keys; otherwise
        // seed the key from the widget's authored value in the .ui layout.
        kVec3 val = doc.evaluate(objUuid, prop, currentTime, widgetId);
        if (doc.tracks[selectedTrackIdx].keyframes.empty())
        {
            if (std::shared_ptr<GuiLayout> layout = findUiTrackLayout(doc.tracks[selectedTrackIdx]))
            {
                if (const GuiWidget* w = layout->findWidget(widgetId))
                {
                    switch (prop)
                    {
                        case AnimTrackProperty::UiX:        val = kVec3(w->x, 0.0f, 0.0f); break;
                        case AnimTrackProperty::UiY:        val = kVec3(w->y, 0.0f, 0.0f); break;
                        case AnimTrackProperty::UiScale:    val = kVec3(w->scale, 0.0f, 0.0f); break;
                        case AnimTrackProperty::UiRotation: val = kVec3(w->rotation, 0.0f, 0.0f); break;
                        case AnimTrackProperty::UiOpacity:  val = kVec3(w->opacity, 0.0f, 0.0f); break;
                        case AnimTrackProperty::UiFrame:    val = kVec3((float)w->flipbookStartFrame, 0.0f, 0.0f); break;
                        default: break;
                    }
                }
            }
        }

        doc.addKeyframe(objUuid, objName, prop, currentTime, val, widgetId, widgetName);
        doc.dirty = true;
        lastPreviewTime = -1.0f;

        if (AnimTrack* track = doc.findTrack(objUuid, prop, widgetId))
        {
            selectedKeyframeIdx = -1;
            for (int i = 0; i < (int)track->keyframes.size(); ++i)
            {
                if (std::abs(track->keyframes[i].time - currentTime) < 0.001f)
                {
                    selectedKeyframeIdx = i;
                    break;
                }
            }
        }

        char uiMsg[256];
        snprintf(uiMsg, sizeof(uiMsg), "Set Key: %s.%s %s @ %.2fs",
                 objName.c_str(), widgetName.c_str(), trackPropName(prop), currentTime);
        setStatusMessage(uiMsg);
        return;
    }

    // Prefer the object's live transform so Set Key records the pose the user
    // actually sees; fall back to the curve value when the object is gone.
    kVec3 val = doc.evaluate(objUuid, prop, currentTime);
    if (kObject* obj = findSceneObject(objUuid))
    {
        switch (prop)
        {
            case AnimTrackProperty::Position:
                val = obj->getPosition();
                break;
            case AnimTrackProperty::Rotation:
                val = obj->getRotationEuler(); // degrees, see applyCinematicPreview()
                break;
            case AnimTrackProperty::Scale:
                val = obj->getScale();
                break;
            case AnimTrackProperty::LookAt:
                if (obj->getType() == NODE_TYPE_CAMERA)
                    val = static_cast<kCamera *>(obj)->getLookAt();
                break;
            default:
                break;
        }
    }

    doc.addKeyframe(objUuid, objName, prop, currentTime, val);
    doc.dirty = true;
    lastPreviewTime = -1.0f;

    // Select the keyframe that was just added/updated.
    if (AnimTrack* track = doc.findTrack(objUuid, prop))
    {
        selectedKeyframeIdx = -1;
        for (int i = 0; i < (int)track->keyframes.size(); ++i)
        {
            if (std::abs(track->keyframes[i].time - currentTime) < 0.001f)
            {
                selectedKeyframeIdx = i;
                break;
            }
        }
    }

    char msg[256];
    snprintf(msg, sizeof(msg), "Set Key: %s %s @ %.2fs",
             objName.c_str(), trackPropName(prop), currentTime);
    setStatusMessage(msg);
}

void PanelAnimation::deleteSelectedKeyframe()
{
    if (selectedTrackIdx < 0 || selectedTrackIdx >= (int)doc.tracks.size()) return;
    auto& track = doc.tracks[selectedTrackIdx];
    if (selectedKeyframeIdx < 0 || selectedKeyframeIdx >= (int)track.keyframes.size()) return;

    track.keyframes.erase(track.keyframes.begin() + selectedKeyframeIdx);
    selectedKeyframeIdx = -1;
    doc.dirty = true;
    lastPreviewTime = -1.0f;
}

// ===========================================================================
// Graph (Curve) Editor Tab
// ===========================================================================

float PanelAnimation::valueToGraphY(float val, float originY, float height) const
{
    float range = 5.0f / graphZoomY;
    float center = originY + height * 0.5f;
    return center - (val / range) * height * 0.5f;
}

float PanelAnimation::graphYToValue(float screenY, float originY, float height) const
{
    float range = 5.0f / graphZoomY;
    float center = originY + height * 0.5f;
    return (center - screenY) / (height * 0.5f) * range;
}

void PanelAnimation::drawGraphEditorTab()
{
    ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x < 10 || avail.y < 10) return;

    bool hasContent = !filePath.empty() || doc.dirty;
    if (!hasContent || doc.type != "scene")
    {
        const char* msg = "Open or create a .cinematic file to edit curves";
        ImVec2 textSize = ImGui::CalcTextSize(msg);
        ImGui::SetCursorPos({ (avail.x - textSize.x) * 0.5f, (avail.y - textSize.y) * 0.5f });
        ImGui::TextDisabled("%s", msg);
        return;
    }

    float selectorW = 180.0f;
    ImGui::BeginChild("##GraphTrackList", { selectorW, avail.y }, true);

    ImGui::Text("Tracks");
    ImGui::Separator();

    for (int i = 0; i < (int)doc.tracks.size(); ++i)
    {
        const auto& t = doc.tracks[i];
        if (t.property == AnimTrackProperty::Event) continue;

        std::string label = trackDisplayLabel(t);
        bool isSelected = (i == graphSelectedTrack);
        if (ImGui::Selectable(label.c_str(), &isSelected))
            graphSelectedTrack = i;
    }

    if (doc.tracks.empty())
        ImGui::TextDisabled("No tracks");

    ImGui::EndChild();

    ImGui::SameLine();

    ImVec2 canvasTL = ImGui::GetCursorScreenPos();
    ImVec2 canvasSize = { avail.x - selectorW - ImGui::GetStyle().ItemSpacing.x, avail.y };

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(canvasTL, canvasTL + canvasSize, true);

    dl->AddRectFilled(canvasTL, canvasTL + canvasSize, IM_COL32(25, 25, 30, 255));

    drawGraphGrid(dl, canvasTL, canvasSize);

    if (graphSelectedTrack >= 0 && graphSelectedTrack < (int)doc.tracks.size())
    {
        const auto& track = doc.tracks[graphSelectedTrack];
        for (int ch = 0; ch < 3; ++ch)
        {
            ImU32 chCol = (ch == 0) ? IM_COL32(255, 80, 80, 200)
                        : (ch == 1) ? IM_COL32(80, 255, 80, 200)
                        : IM_COL32(80, 80, 255, 200);
            drawGraphCurve(dl, track, canvasTL, canvasSize, ch);
        }

        for (int ki = 0; ki < (int)track.keyframes.size(); ++ki)
        {
            const auto& kf = track.keyframes[ki];
            float kx = timeToScreen(kf.time, canvasTL.x, canvasSize.x);

            for (int ch = 0; ch < 3; ++ch)
            {
                float val = (ch == 0) ? kf.value.x : (ch == 1) ? kf.value.y : kf.value.z;
                float ky = valueToGraphY(val, canvasTL.y, canvasSize.y);

                bool isSelected = (ki == graphSelectedKey);
                ImU32 chCol = (ch == 0) ? IM_COL32(255, 80, 80, 200)
                            : (ch == 1) ? IM_COL32(80, 255, 80, 200)
                            : IM_COL32(80, 80, 255, 200);

                dl->AddCircleFilled({ kx, ky }, isSelected ? 5.0f : 3.5f, chCol);
                if (isSelected)
                    dl->AddCircle({ kx, ky }, 6.0f, IM_COL32(255, 255, 100, 255), 0, 2.0f);
            }
        }
    }

    ImGui::SetCursorScreenPos(canvasTL);
    ImGui::InvisibleButton("##graphCanvas", canvasSize,
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);

    bool hovered = ImGui::IsItemHovered();
    ImVec2 mouse = ImGui::GetIO().MousePos;

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyAlt)
    {
        bool hitKey = false;
        if (graphSelectedTrack >= 0 && graphSelectedTrack < (int)doc.tracks.size())
        {
            const auto& track = doc.tracks[graphSelectedTrack];
            for (int ki = 0; ki < (int)track.keyframes.size(); ++ki)
            {
                const auto& kf = track.keyframes[ki];
                float kx = timeToScreen(kf.time, canvasTL.x, canvasSize.x);
                for (int ch = 0; ch < 3; ++ch)
                {
                    float val = (ch == 0) ? kf.value.x : (ch == 1) ? kf.value.y : kf.value.z;
                    float ky = valueToGraphY(val, canvasTL.y, canvasSize.y);
                    float dx = mouse.x - kx, dy = mouse.y - ky;
                    if (dx * dx + dy * dy < 8.0f * 8.0f)
                    {
                        graphSelectedKey = ki;
                        isDraggingGraphKey = true;
                        hitKey = true;
                        break;
                    }
                }
                if (hitKey) break;
            }
        }
        if (!hitKey)
            graphSelectedKey = -1;
    }

    if (isDraggingGraphKey && ImGui::IsMouseDown(ImGuiMouseButton_Left) && graphSelectedTrack >= 0)
    {
        if (graphSelectedKey >= 0 && graphSelectedKey < (int)doc.tracks[graphSelectedTrack].keyframes.size())
        {
            auto& kf = doc.tracks[graphSelectedTrack].keyframes[graphSelectedKey];
            float newTime = screenToTime(mouse.x, canvasTL.x, canvasSize.x);
            newTime = std::max(0.0f, std::min(newTime, doc.duration));
            kf.time = newTime;

            for (int ch = 0; ch < 3; ++ch)
            {
                float ky = valueToGraphY((ch == 0) ? kf.value.x : (ch == 1) ? kf.value.y : kf.value.z,
                                        canvasTL.y, canvasSize.y);
                if (std::abs(mouse.y - ky) < 10.0f)
                {
                    float newVal = graphYToValue(mouse.y, canvasTL.y, canvasSize.y);
                    if (ch == 0) kf.value.x = newVal;
                    else if (ch == 1) kf.value.y = newVal;
                    else kf.value.z = newVal;
                    break;
                }
            }

            doc.dirty = true;
            doc.sortKeyframes();
        }
    }

    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        isDraggingGraphKey = false;

    if (hovered && ((ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) ||
        (ImGui::GetIO().KeyAlt && ImGui::IsMouseDragging(ImGuiMouseButton_Left))))
    {
        graphOffsetX += ImGui::GetIO().MouseDelta.x * 0.01f;
        graphOffsetY -= ImGui::GetIO().MouseDelta.y * 0.01f;
    }

    if (hovered && ImGui::GetIO().MouseWheel != 0.0f)
    {
        if (ImGui::GetIO().KeyCtrl)
            graphZoomY = std::max(0.1f, std::min(10.0f, graphZoomY + ImGui::GetIO().MouseWheel * 0.1f));
        else
            graphZoomX = std::max(0.1f, std::min(10.0f, graphZoomX + ImGui::GetIO().MouseWheel * 0.1f));
    }

    if (ImGui::IsWindowFocused() && ImGui::IsKeyPressed(ImGuiKey_Delete) && graphSelectedKey >= 0)
    {
        if (graphSelectedTrack >= 0 && graphSelectedTrack < (int)doc.tracks.size())
        {
            auto& track = doc.tracks[graphSelectedTrack];
            if (graphSelectedKey >= 0 && graphSelectedKey < (int)track.keyframes.size())
            {
                track.keyframes.erase(track.keyframes.begin() + graphSelectedKey);
                graphSelectedKey = -1;
                doc.dirty = true;
            }
        }
    }

    dl->PopClipRect();
}

void PanelAnimation::drawGraphGrid(ImDrawList* dl, ImVec2 origin, ImVec2 size)
{
    float range = 5.0f / graphZoomY;
    float step = 0.5f;
    float centerY = origin.y + size.y * 0.5f;

    for (float val = -range; val <= range; val += step)
    {
        float y = valueToGraphY(val, origin.y, size.y);
        if (y < origin.y || y > origin.y + size.y) continue;

        bool isZero = (std::abs(val) < 0.01f);
        dl->AddLine({ origin.x, y }, { origin.x + size.x, y },
                    isZero ? IM_COL32(80, 80, 80, 255) : IM_COL32(50, 50, 50, 255));

        if (!isZero && graphZoomY >= 0.5f)
        {
            char label[16];
            snprintf(label, sizeof(label), "%.1f", val);
            dl->AddText({ origin.x + 2, y - 7 }, IM_COL32(120, 120, 120, 200), label);
        }
    }

    float pixelsPerSec = 100.0f * graphZoomX;
    float startTime = 0.0f;
    float endTime = 0.0f + size.x / pixelsPerSec + 0.5f;
    float zeroX = timeToScreen(0.0f, origin.x, size.x);

    for (float t = startTime; t <= endTime; t += 0.5f)
    {
        float x = timeToScreen(t, origin.x, size.x);
        if (x < origin.x || x > origin.x + size.x) continue;
        bool isSec = (std::abs(t - (float)round(t)) < 0.01f);
        dl->AddLine({ x, origin.y }, { x, origin.y + size.y },
                    isSec ? IM_COL32(60, 60, 60, 255) : IM_COL32(40, 40, 40, 255));
    }

    dl->AddLine({ zeroX, origin.y }, { zeroX, origin.y + size.y }, IM_COL32(80, 80, 80, 255));
    dl->AddLine({ origin.x, centerY }, { origin.x + size.x, centerY }, IM_COL32(80, 80, 80, 255));
}

void PanelAnimation::drawGraphCurve(ImDrawList* dl, const AnimTrack& track,
                                     ImVec2 origin, ImVec2 size, int channel)
{
    if (track.keyframes.size() < 2) return;

    ImU32 col = (channel == 0) ? IM_COL32(255, 80, 80, 180)
              : (channel == 1) ? IM_COL32(80, 255, 80, 180)
              : IM_COL32(80, 80, 255, 180);

    const int segments = 100;
    for (int i = 0; i < segments; ++i)
    {
        float t0 = (float)i / segments * doc.duration;
        float t1 = (float)(i + 1) / segments * doc.duration;

        kVec3 v0 = doc.evaluate(track.objectUuid, track.property, t0, track.widgetId);
        kVec3 v1 = doc.evaluate(track.objectUuid, track.property, t1, track.widgetId);

        float val0 = (channel == 0) ? v0.x : (channel == 1) ? v0.y : v0.z;
        float val1 = (channel == 0) ? v1.x : (channel == 1) ? v1.y : v1.z;

        float x0 = timeToScreen(t0, origin.x, size.x);
        float y0 = valueToGraphY(val0, origin.y, size.y);
        float x1 = timeToScreen(t1, origin.x, size.x);
        float y1 = valueToGraphY(val1, origin.y, size.y);

        dl->AddLine({ x0, y0 }, { x1, y1 }, col, 1.5f);
    }

    if (graphSelectedKey >= 0 && graphSelectedKey < (int)track.keyframes.size())
    {
        const auto& kf = track.keyframes[graphSelectedKey];
        float kx = timeToScreen(kf.time, origin.x, size.x);

        for (int ch = 0; ch < 3; ++ch)
        {
            float val = (ch == 0) ? kf.value.x : (ch == 1) ? kf.value.y : kf.value.z;
            float ky = valueToGraphY(val, origin.y, size.y);

            if (ch == channel)
            {
                float ltx = kx - 20.0f;
                float lty = ky - (channel == 0 ? kf.leftTangent.x : channel == 1 ? kf.leftTangent.y : kf.leftTangent.z) * 10.0f;
                dl->AddLine({ kx, ky }, { ltx, lty }, IM_COL32(200, 200, 200, 100), 1.0f);
                dl->AddCircleFilled({ ltx, lty }, 3.0f, IM_COL32(200, 200, 200, 120));

                float rtx = kx + 20.0f;
                float rty = ky - (channel == 0 ? kf.rightTangent.x : channel == 1 ? kf.rightTangent.y : kf.rightTangent.z) * 10.0f;
                dl->AddLine({ kx, ky }, { rtx, rty }, IM_COL32(200, 200, 200, 100), 1.0f);
                dl->AddCircleFilled({ rtx, rty }, 3.0f, IM_COL32(200, 200, 200, 120));
            }
        }
    }
}
