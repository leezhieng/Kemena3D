#include "panel_particle.h"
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

// ---------------------------------------------------------------------------
// Sprite-sheet crop helpers
// ---------------------------------------------------------------------------

// Normalizes a normalized crop rectangle (u0, v0, u1, v1) to 0..1, keeps the
// coordinate order and enforces a minimum size so the box never degenerates.
static void normalizeCropRect(float r[4], float minSize = 0.02f)
{
    for (int i = 0; i < 4; ++i)
        r[i] = std::clamp(r[i], 0.0f, 1.0f);
    if (r[2] < r[0]) std::swap(r[0], r[2]);
    if (r[3] < r[1]) std::swap(r[1], r[3]);
    if (r[2] - r[0] < minSize)
    {
        const float maxStart = 1.0f - minSize;
        r[0] = (r[0] < maxStart) ? r[0] : maxStart;
        r[2] = (r[0] + minSize < 1.0f) ? (r[0] + minSize) : 1.0f;
        if (r[2] - r[0] < minSize)
            r[0] = (r[2] - minSize > 0.0f) ? (r[2] - minSize) : 0.0f;
    }
    if (r[3] - r[1] < minSize)
    {
        const float maxStart = 1.0f - minSize;
        r[1] = (r[1] < maxStart) ? r[1] : maxStart;
        r[3] = (r[1] + minSize < 1.0f) ? (r[1] + minSize) : 1.0f;
        if (r[3] - r[1] < minSize)
            r[1] = (r[3] - minSize > 0.0f) ? (r[3] - minSize) : 0.0f;
    }
}

// Resolves the sprite texture of an emitter so the crop editor can show it.
// Accepts an Assets-relative path, a path with an "Assets/" or absolute
// prefix, or a unique filename match against the project image assets.
// Returns the GL texture id (0 when not resolvable) and writes the pixel size.
static uint32_t particleSpritePreviewTexture(Manager* manager, const std::string& spritePath, ImVec2& outSize)
{
    outSize = ImVec2(0.0f, 0.0f);
    if (!manager || spritePath.empty())
        return 0;

    auto normalize = [](const std::string& s)
    {
        std::string out = s;
        for (char& c : out)
            c = (char)std::tolower((unsigned char)c);
        std::replace(out.begin(), out.end(), '\\', '/');
        return out;
    };

    std::string needle = normalize(spritePath);
    if (!manager->projectPath.empty())
    {
        const std::string assetsPrefix = normalize(manager->projectPath.generic_string() +
                                                   "/Assets/");
        if (needle.compare(0, assetsPrefix.size(), assetsPrefix) == 0)
            needle = needle.substr(assetsPrefix.size());
    }
    if (needle.compare(0, 7, "assets/") == 0)
        needle = needle.substr(7);

    const std::string needleFile = fs::path(needle).filename().string();
    std::string fileFallback;
    int fileMatches = 0;
    std::string uuid;
    for (const auto& kv : manager->fileMap)
    {
        if (kv.second.type != "image")
            continue;
        const std::string cand = normalize(kv.second.path);
        if (cand == needle)
        {
            uuid = kv.first;
            break;
        }
        if (cand.size() > needle.size() &&
            cand.compare(cand.size() - needle.size(), needle.size(), needle) == 0)
        {
            uuid = kv.first;
            break;
        }
        if (needle.size() > cand.size() &&
            needle.compare(needle.size() - cand.size(), cand.size(), cand) == 0)
        {
            uuid = kv.first;
            break;
        }
        if (!needleFile.empty() && fs::path(cand).filename().string() == needleFile)
        {
            fileFallback = kv.first;
            ++fileMatches;
        }
    }
    if (uuid.empty() && fileMatches == 1)
        uuid = fileFallback;
    if (uuid.empty())
        return 0;

    if (kTexture2D* tex = manager->getProjectTexture(uuid, "particleSprite"))
    {
        if (tex->getTextureID() != 0)
        {
            outSize = ImVec2((float)tex->getWidth(), (float)tex->getHeight());
            return tex->getTextureID();
        }
    }
    return 0;
}

/**
 * @brief Interactive normalized (u0, v0, u1, v1) sprite-sheet crop editor.
 *
 * Mirrors the UI editor's image crop control: shows the whole texture with the
 * area outside the crop dimmed, an outline and eight grab handles plus
 * drag-to-move and numeric DragFloat4 fields.
 *
 * @return true when @p crop was modified.
 */
static bool drawParticleSpriteCropControls(uint32_t glId, ImVec2 texSize, float crop[4])
{
    bool changed = false;
    const float minSize = 0.02f;
    const float original[4] = { crop[0], crop[1], crop[2], crop[3] };

    if (ImGui::DragFloat4("Crop Rect", crop, 0.005f, 0.0f, 1.0f, "%.3f"))
        changed = true;
    normalizeCropRect(crop, minSize);

    float availW = ImGui::GetContentRegionAvail().x;
    if (availW < 32.0f) availW = 32.0f;
    const float aspect = (texSize.x > 0.0f && texSize.y > 0.0f) ? (texSize.x / texSize.y) : 1.0f;
    float dispW = availW;
    float dispH = dispW / aspect;
    const float maxH = 220.0f;
    if (dispH > maxH)
    {
        dispH = maxH;
        dispW = dispH * aspect;
    }
    const ImVec2 areaMin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##particlecroparea", ImVec2(availW, dispH));
    const ImVec2 imgMin(areaMin.x + (availW - dispW) * 0.5f, areaMin.y);
    const ImVec2 imgMax(imgMin.x + dispW, imgMin.y + dispH);
    const ImVec2 imgSize(dispW, dispH);

    auto toScreen = [&](float u, float v) -> ImVec2
    {
        return ImVec2(imgMin.x + u * imgSize.x, imgMin.y + v * imgSize.y);
    };
    ImVec2 c0 = toScreen(crop[0], crop[1]);
    ImVec2 c1 = toScreen(crop[2], crop[3]);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float hit = 8.0f;
    enum Handle { None, Move, Left, Right, Top, Bottom, TopLeft, TopRight, BottomLeft, BottomRight };
    Handle over = None;
    if (glId != 0)
    {
        const bool nearX = mouse.x >= c0.x - hit && mouse.x <= c1.x + hit;
        const bool nearY = mouse.y >= c0.y - hit && mouse.y <= c1.y + hit;
        if (nearX && nearY)
        {
            const bool onL = fabsf(mouse.x - c0.x) <= hit;
            const bool onR = fabsf(mouse.x - c1.x) <= hit;
            const bool onT = fabsf(mouse.y - c0.y) <= hit;
            const bool onB = fabsf(mouse.y - c1.y) <= hit;
            if (onL && onT) over = TopLeft;
            else if (onR && onT) over = TopRight;
            else if (onL && onB) over = BottomLeft;
            else if (onR && onB) over = BottomRight;
            else if (onL) over = Left;
            else if (onR) over = Right;
            else if (onT) over = Top;
            else if (onB) over = Bottom;
            else if (mouse.x > c0.x && mouse.x < c1.x &&
                     mouse.y > c0.y && mouse.y < c1.y)
                over = Move;
        }
    }

    static ImGuiID activeCropItem = 0;
    static Handle activeHandle = None;
    const ImGuiID itemId = ImGui::GetItemID();
    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && over != None)
    {
        activeCropItem = itemId;
        activeHandle = over;
    }
    if (activeCropItem == itemId && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        activeCropItem = 0;
        activeHandle = None;
    }
    if (activeCropItem == itemId && activeHandle != None)
    {
        if (activeHandle == Move)
        {
            const ImVec2 d = ImGui::GetIO().MouseDelta;
            const float cw = crop[2] - crop[0];
            const float ch = crop[3] - crop[1];
            const float nx = ImClamp(crop[0] + d.x / imgSize.x, 0.0f, 1.0f - cw);
            const float ny = ImClamp(crop[1] + d.y / imgSize.y, 0.0f, 1.0f - ch);
            crop[0] = nx; crop[1] = ny;
            crop[2] = nx + cw; crop[3] = ny + ch;
        }
        else
        {
            const float nx = ImClamp((mouse.x - imgMin.x) / imgSize.x, 0.0f, 1.0f);
            const float ny = ImClamp((mouse.y - imgMin.y) / imgSize.y, 0.0f, 1.0f);
            if (activeHandle == Left || activeHandle == TopLeft || activeHandle == BottomLeft)
                crop[0] = ImMin(nx, crop[2] - minSize);
            if (activeHandle == Right || activeHandle == TopRight || activeHandle == BottomRight)
                crop[2] = ImMax(nx, crop[0] + minSize);
            if (activeHandle == Top || activeHandle == TopLeft || activeHandle == TopRight)
                crop[1] = ImMin(ny, crop[3] - minSize);
            if (activeHandle == Bottom || activeHandle == BottomLeft || activeHandle == BottomRight)
                crop[3] = ImMax(ny, crop[1] + minSize);
        }
        normalizeCropRect(crop, minSize);
        c0 = toScreen(crop[0], crop[1]);
        c1 = toScreen(crop[2], crop[3]);
    }

    const bool cropHovered = ImGui::IsItemHovered() ||
                             (activeCropItem == itemId && activeHandle != None);
    if (cropHovered)
    {
        if (over == Left || over == Right)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        else if (over == Top || over == Bottom)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        else if (over == TopLeft || over == BottomRight)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
        else if (over == TopRight || over == BottomLeft)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (glId != 0)
        dl->AddImage((ImTextureRef)(intptr_t)glId, imgMin, imgMax);
    else
        dl->AddRectFilled(imgMin, imgMax, IM_COL32(35, 35, 42, 255));
    dl->AddRect(imgMin, imgMax, IM_COL32(120, 120, 130, 200));
    const ImU32 shade = IM_COL32(0, 0, 0, 150);
    dl->AddRectFilled(imgMin, ImVec2(imgMax.x, c0.y), shade);
    dl->AddRectFilled(ImVec2(imgMin.x, c1.y), imgMax, shade);
    dl->AddRectFilled(ImVec2(imgMin.x, c0.y), ImVec2(c0.x, c1.y), shade);
    dl->AddRectFilled(ImVec2(c1.x, c0.y), ImVec2(imgMax.x, c1.y), shade);
    dl->AddRect(c0, c1, IM_COL32(255, 200, 80, 255), 0.0f, 0, 2.0f);
    const float hs = 4.0f;
    const ImU32 hc = IM_COL32(255, 220, 120, 255);
    const ImVec2 mids[4] = {
        ImVec2((c0.x + c1.x) * 0.5f, c0.y),
        ImVec2((c0.x + c1.x) * 0.5f, c1.y),
        ImVec2(c0.x, (c0.y + c1.y) * 0.5f),
        ImVec2(c1.x, (c0.y + c1.y) * 0.5f)
    };
    const ImVec2 corners[4] = {
        c0, ImVec2(c1.x, c0.y), ImVec2(c0.x, c1.y), c1
    };
    for (const ImVec2& h : mids)
        dl->AddRectFilled(ImVec2(h.x - hs, h.y - hs), ImVec2(h.x + hs, h.y + hs), hc);
    for (const ImVec2& h : corners)
        dl->AddRectFilled(ImVec2(h.x - hs, h.y - hs), ImVec2(h.x + hs, h.y + hs), hc);

    if (ImGui::Button("Reset Crop"))
    {
        crop[0] = 0.0f; crop[1] = 0.0f; crop[2] = 1.0f; crop[3] = 1.0f;
        changed = true;
    }
    for (int i = 0; i < 4; ++i)
        if (crop[i] != original[i]) changed = true;
    return changed;
}

// ===========================================================================
// ParticleEmitterDef serialisation
// ===========================================================================

json ParticleEmitterDef::toJson() const
{
    json j;
    j["name"]             = name;
    j["start_time"]       = startTime;
    j["end_time"]         = endTime;
    j["forever"]          = forever;
    j["emission_rate"]    = emissionRate;
    j["max_particles"]    = maxParticles;
    j["lifetime"]         = lifetime;
    j["lifetime_var"]     = lifetimeVar;
    j["speed"]            = speed;
    j["speed_var"]        = speedVar;
    j["start_velocity"]   = {{"x", startVelocity.x}, {"y", startVelocity.y}, {"z", startVelocity.z}};
    j["velocity_variance"] = {{"x", velocityVariance.x}, {"y", velocityVariance.y}, {"z", velocityVariance.z}};
    j["gravity_scale"]    = gravityScale;
    j["shape"]            = (int)shape;
    j["shape_size"]       = {{"x", shapeSize.x}, {"y", shapeSize.y}, {"z", shapeSize.z}};
    j["color_start"]      = {{"r", colorStart.r}, {"g", colorStart.g}, {"b", colorStart.b}, {"a", colorStart.a}};
    j["color_end"]        = {{"r", colorEnd.r},   {"g", colorEnd.g},   {"b", colorEnd.b},   {"a", colorEnd.a}};
    j["size_start"]       = sizeStart;
    j["size_end"]         = sizeEnd;
    j["sprite_path"]      = spritePath;
    j["mesh_uuid"]        = meshUuid;
    j["material_uuid"]    = materialUuid;
    j["physics_enabled"]  = physicsEnabled;
    j["physics_mass"]     = physicsMass;
    j["physics_drag"]     = physicsDrag;

    j["uuid"]           = uuid;
    j["active"]         = active;
    j["prewarm"]        = prewarm;
    j["pre_emit_count"] = preEmitCount;
    j["local_space"]    = localSpace;
    j["start_rotation"] = startRotation;
    j["rotation_var"]   = rotationVar;
    j["angular_velocity"] = angularVelocity;
    j["angular_velocity_var"] = angularVelocityVar;
    j["shape_surface"]  = shapeSurface;
    j["collide_ground"] = collideGround;
    j["ground_y"]       = groundY;
    j["bounce"]         = bounce;
    j["friction"]       = friction;
    j["render_mode"]    = (int)renderMode;
    j["blend_mode"]     = (int)blendMode;
    j["sprite_columns"] = spriteColumns;
    j["sprite_rows"]    = spriteRows;
    j["sprite_fps"]     = spriteFps;
    j["sprite_animate"] = spriteAnimate;
    j["sprite_random_frame"] = spriteRandomFrame;
    j["sprite_crop_enabled"] = spriteCropEnabled;
    j["sprite_crop"] = json::array({ spriteCropRect[0], spriteCropRect[1],
                                     spriteCropRect[2], spriteCropRect[3] });
    j["mesh_scale"]     = meshScale;
    j["trail_width"]    = trailWidth;
    j["trail_time"]     = trailTime;
    j["trail_segments"] = trailSegments;

    j["audio_uuid"]     = audioUuid;
    j["audio_path"]     = audioPath;
    j["audio_volume"]   = audioVolume;
    j["audio_loop"]     = audioLoop;
    j["audio_fade_in"]  = audioFadeIn;
    j["audio_fade_out"] = audioFadeOut;

    if (!bursts.empty())
    {
        json arr = json::array();
        for (auto &b : bursts)
            arr.push_back({{"time", b.time}, {"count", b.count}});
        j["bursts"] = arr;
    }
    if (!affectors.empty())
    {
        json arr = json::array();
        for (auto &a : affectors)
            arr.push_back({
                {"enabled", a.enabled},
                {"type", (int)a.type},
                {"strength", a.strength},
                {"vector", {{"x", a.vector.x}, {"y", a.vector.y}, {"z", a.vector.z}}},
                {"radius", a.radius},
                {"frequency", a.frequency}
            });
        j["affectors"] = arr;
    }

    if (!sizeOverLifetime.keys.empty())
    {
        json curve = json::array();
        for (auto& k : sizeOverLifetime.keys)
            curve.push_back({{"t", k.time}, {"v", k.value}});
        j["size_curve"] = curve;
    }
    if (!colorOverLifetime.keys.empty())
    {
        json curve = json::array();
        for (auto& k : colorOverLifetime.keys)
            curve.push_back({{"t", k.time}, {"r", k.value.r}, {"g", k.value.g}, {"b", k.value.b}, {"a", k.value.a}});
        j["color_curve"] = curve;
    }
    if (!speedOverLifetime.keys.empty())
    {
        json curve = json::array();
        for (auto& k : speedOverLifetime.keys)
            curve.push_back({{"t", k.time}, {"v", k.value}});
        j["speed_curve"] = curve;
    }

    return j;
}

void ParticleEmitterDef::fromJson(const json& j)
{
    name            = j.value("name", "Emitter");
    startTime       = j.value("start_time", 0.0f);
    endTime         = j.value("end_time", 5.0f);
    forever         = j.value("forever", false);
    emissionRate    = j.value("emission_rate", 10.0f);
    maxParticles    = j.value("max_particles", 100);
    lifetime        = j.value("lifetime", 2.0f);
    lifetimeVar     = j.value("lifetime_var", 0.0f);
    speed           = j.value("speed", 1.0f);
    speedVar        = j.value("speed_var", 0.2f);
    if (j.contains("start_velocity") && j["start_velocity"].is_object())
        startVelocity = kVec3(j["start_velocity"].value("x", 0.0f),
                              j["start_velocity"].value("y", 1.0f),
                              j["start_velocity"].value("z", 0.0f));
    if (j.contains("velocity_variance") && j["velocity_variance"].is_object())
        velocityVariance = kVec3(j["velocity_variance"].value("x", 0.1f),
                                 j["velocity_variance"].value("y", 0.1f),
                                 j["velocity_variance"].value("z", 0.1f));
    gravityScale    = j.value("gravity_scale", 1.0f);
    shape           = (ParticleEmitShape)j.value("shape", 2);
    if (j.contains("shape_size"))
    {
        shapeSize.x = j["shape_size"].value("x", 0.5f);
        shapeSize.y = j["shape_size"].value("y", 1.0f);
        shapeSize.z = j["shape_size"].value("z", 0.5f);
    }
    if (j.contains("color_start"))
    {
        colorStart.r = j["color_start"].value("r", 1.0f);
        colorStart.g = j["color_start"].value("g", 1.0f);
        colorStart.b = j["color_start"].value("b", 1.0f);
        colorStart.a = j["color_start"].value("a", 1.0f);
    }
    if (j.contains("color_end"))
    {
        colorEnd.r = j["color_end"].value("r", 1.0f);
        colorEnd.g = j["color_end"].value("g", 1.0f);
        colorEnd.b = j["color_end"].value("b", 1.0f);
        colorEnd.a = j["color_end"].value("a", 0.0f);
    }
    sizeStart  = j.value("size_start", 0.1f);
    sizeEnd    = j.value("size_end", 0.0f);
    spritePath = j.value("sprite_path", "");
    meshUuid   = j.value("mesh_uuid", "");
    materialUuid = j.value("material_uuid", "");
    physicsEnabled = j.value("physics_enabled", false);
    physicsMass    = j.value("physics_mass", 0.1f);
    physicsDrag    = j.value("physics_drag", 0.0f);

    uuid = j.value("uuid", std::string());
    active = j.value("active", true);
    prewarm = j.value("prewarm", 0.0f);
    preEmitCount = j.value("pre_emit_count", 0);
    localSpace = j.value("local_space", false);
    startRotation = j.value("start_rotation", 0.0f);
    rotationVar = j.value("rotation_var", 0.0f);
    angularVelocity = j.value("angular_velocity", 0.0f);
    angularVelocityVar = j.value("angular_velocity_var", 0.0f);
    shapeSurface = j.value("shape_surface", false);
    collideGround = j.value("collide_ground", false);
    groundY = j.value("ground_y", 0.0f);
    bounce = j.value("bounce", 0.5f);
    friction = j.value("friction", 0.2f);
    renderMode = (ParticleRenderMode)j.value("render_mode", (int)renderMode);
    blendMode = (ParticleBlendMode)j.value("blend_mode", (int)blendMode);
    spriteColumns = j.value("sprite_columns", 1);
    spriteRows = j.value("sprite_rows", 1);
    spriteFps = j.value("sprite_fps", 0.0f);
    spriteAnimate = j.value("sprite_animate", true);
    spriteRandomFrame = j.value("sprite_random_frame", true);
    spriteCropEnabled = j.value("sprite_crop_enabled", false);
    spriteCropRect[0] = 0.0f; spriteCropRect[1] = 0.0f;
    spriteCropRect[2] = 1.0f; spriteCropRect[3] = 1.0f;
    if (j.contains("sprite_crop") && j["sprite_crop"].is_array() && j["sprite_crop"].size() == 4)
    {
        for (int i = 0; i < 4; ++i)
            spriteCropRect[i] = j["sprite_crop"][i].get<float>();
        normalizeCropRect(spriteCropRect);
    }
    meshScale = j.value("mesh_scale", 1.0f);
    trailWidth = j.value("trail_width", 0.05f);
    trailTime = j.value("trail_time", 0.3f);
    trailSegments = j.value("trail_segments", 8);

    audioUuid    = j.value("audio_uuid", std::string());
    audioPath    = j.value("audio_path", std::string());
    audioVolume  = j.value("audio_volume", 1.0f);
    audioLoop    = j.value("audio_loop", false);
    audioFadeIn  = j.value("audio_fade_in", 0.0f);
    audioFadeOut = j.value("audio_fade_out", 0.0f);

    bursts.clear();
    if (j.contains("bursts") && j["bursts"].is_array())
        for (auto &bj : j["bursts"])
            bursts.push_back({bj.value("time", 0.0f), bj.value("count", 1)});

    affectors.clear();
    if (j.contains("affectors") && j["affectors"].is_array())
    {
        for (auto &aj : j["affectors"])
        {
            kParticle::Affector a;
            a.enabled = aj.value("enabled", true);
            a.type = (kParticle::AffectorType)aj.value("type", 0);
            a.strength = aj.value("strength", 1.0f);
            if (aj.contains("vector"))
                a.vector = kVec3(aj["vector"].value("x", 0.0f),
                                 aj["vector"].value("y", -9.81f),
                                 aj["vector"].value("z", 0.0f));
            a.radius = aj.value("radius", 2.0f);
            a.frequency = aj.value("frequency", 1.0f);
            affectors.push_back(a);
        }
    }

    sizeOverLifetime.keys.clear();
    if (j.contains("size_curve") && j["size_curve"].is_array())
        for (auto& k : j["size_curve"])
            sizeOverLifetime.keys.push_back({k.value("t", 0.0f), k.value("v", 1.0f)});

    colorOverLifetime.keys.clear();
    if (j.contains("color_curve") && j["color_curve"].is_array())
        for (auto& k : j["color_curve"])
            colorOverLifetime.keys.push_back({k.value("t", 0.0f),
                kVec4(k.value("r",1.f), k.value("g",1.f), k.value("b",1.f), k.value("a",1.f))});

    speedOverLifetime.keys.clear();
    if (j.contains("speed_curve") && j["speed_curve"].is_array())
        for (auto& k : j["speed_curve"])
            speedOverLifetime.keys.push_back({k.value("t", 0.0f), k.value("v", 1.0f)});
}

// ===========================================================================
// ParticleDoc serialisation
// ===========================================================================

json ParticleDoc::toJson() const
{
    json j;
    j["uuid"]     = uuid;
    j["name"]     = name;
    j["duration"] = duration;
    j["looping"]  = looping;

    json emittersArr = json::array();
    for (auto& e : emitters)
        emittersArr.push_back(e.toJson());
    j["emitters"] = emittersArr;

    return j;
}

void ParticleDoc::fromJson(const json& j)
{
    uuid     = j.value("uuid", "");
    name     = j.value("name", "Particle System");
    duration = j.value("duration", 5.0f);
    looping  = j.value("looping", true);

    emitters.clear();
    if (j.contains("emitters") && j["emitters"].is_array())
    {
        for (auto& ej : j["emitters"])
        {
            ParticleEmitterDef e;
            e.fromJson(ej);
            emitters.push_back(e);
        }
    }
}

// ===========================================================================
// Helpers
// ===========================================================================

static const char* shapeName(ParticleEmitShape s)
{
    switch (s)
    {
        case ParticleEmitShape::Point:      return "Point";
        case ParticleEmitShape::Sphere:     return "Sphere";
        case ParticleEmitShape::Cone:       return "Cone";
        case ParticleEmitShape::Box:        return "Box";
        case ParticleEmitShape::Hemisphere: return "Hemisphere";
        case ParticleEmitShape::Circle:     return "Circle";
        case ParticleEmitShape::Ring:       return "Ring";
        case ParticleEmitShape::Line:       return "Line";
        case ParticleEmitShape::Cylinder:   return "Cylinder";
    }
    return "Point";
}

namespace
{
    std::string particleGenerateUuid()
    {
        static std::random_device rd;
        static std::mt19937_64 gen(rd());
        static std::uniform_int_distribution<uint64_t> dist;

        uint64_t high = dist(gen);
        uint64_t low  = dist(gen);
        high &= 0xFFFFFFFFFFFF0FFFULL;
        high |= 0x0000000000004000ULL;
        low  &= 0x3FFFFFFFFFFFFFFFULL;
        low  |= 0x8000000000000000ULL;

        std::stringstream ss;
        ss << std::hex << std::setfill('0');
        ss << std::setw(8) << (uint32_t)(high >> 32) << "-";
        ss << std::setw(4) << (uint16_t)(high >> 16) << "-";
        ss << std::setw(4) << (uint16_t)(high)       << "-";
        ss << std::setw(4) << (uint16_t)(low >> 48)  << "-";
        ss << std::setw(12)<< (low & 0x0000FFFFFFFFFFFFULL);
        return ss.str();
    }
}

std::string PanelParticle::generateUuid()
{
    return particleGenerateUuid();
}

void SDLCALL PanelParticle::saveParticleCallback(void* userdata, const char* const* filelist, int filter)
{
    if (!filelist || !filelist[0]) return;
    PanelParticle* self = static_cast<PanelParticle*>(userdata);
    std::string path = filelist[0];
    if (path.size() < 9 || path.substr(path.size() - 9) != ".particle")
        path += ".particle";

    self->doc.uuid = self->doc.uuid.empty() ? generateUuid() : self->doc.uuid;
    self->doc.name = fs::path(path).stem().string();
    json j = self->doc.toJson();
    std::ofstream ofs(path);
    ofs << j.dump(2);
    self->filePath = path;
    self->doc.dirty = false;
    ++self->revision;
    if (self->manager)
        self->manager->onParticleAssetSaved(path);
}

// ===========================================================================
// PanelParticle implementation
// ===========================================================================

PanelParticle::PanelParticle(kGuiManager* setGui, Manager* setManager)
    : gui(setGui), manager(setManager)
{
    newDoc();
}

void PanelParticle::newDoc()
{
    doc = ParticleDoc();
    doc.uuid = generateUuid();
    doc.name = "New Particle System";
    doc.duration = 5.0f;
    doc.looping = true;
    doc.dirty = false;
    filePath.clear();
    currentTime = 0.0f;
    isPlaying = true;
    // Start with a usable default emitter so a freshly created particle asset
    // plays immediately (world preview, UI Particle widget, attached objects).
    ParticleEmitterDef emitter;
    emitter.uuid = generateUuid();
    emitter.name = "Emitter 1";
    emitter.startTime = 0.0f;
    emitter.endTime = doc.duration;
    doc.emitters.push_back(emitter);
    selectedEmitter = 0;
    ++revision;
}

void PanelParticle::newDocument()
{
    newDoc();
}

void PanelParticle::loadDoc(const std::string& path)
{
    std::ifstream ifs(path);
    if (!ifs.is_open()) return;

    try
    {
        json j = json::parse(ifs);
        doc.fromJson(j);
        filePath = path;
        // The particle system's name always follows the asset file name.
        doc.name = fs::path(path).stem().string();
        doc.dirty = false;
        selectedEmitter = doc.emitters.empty() ? -1 : 0;
        currentTime = 0.0f;
        isPlaying = true;
        ++revision;
    }
    catch (...) {}
}

void PanelParticle::saveDoc()
{
    if (filePath.empty())
    {
        saveDocAs();
        return;
    }

    doc.uuid = doc.uuid.empty() ? generateUuid() : doc.uuid;
    doc.name = fs::path(filePath).stem().string();
    json j = doc.toJson();
    std::ofstream ofs(filePath);
    ofs << j.dump(2);
    ofs.close();
    doc.dirty = false;
    ++revision;
    // Refresh linked scene objects, the running simulation and UI Particle
    // widgets with the newly saved parameters.
    if (manager)
        manager->onParticleAssetSaved(filePath);
}

void PanelParticle::saveDocAs()
{
    SDL_DialogFileFilter filters[] = {
        {"Particle System", "particle"},
        {"All Files",       "*"}
    };
    SDL_ShowSaveFileDialog(
        saveParticleCallback,
        this,
        manager->getWindow()->getSdlWindow(),
        filters,
        SDL_arraysize(filters),
        (doc.name + ".particle").c_str()
    );
}

void PanelParticle::openFile(const std::string& path)
{
    loadDoc(path);
}

bool PanelParticle::saveTo(const std::string &path)
{
    if (path.empty())
        return false;
    if (doc.uuid.empty())
        doc.uuid = generateUuid();
    doc.name = fs::path(path).stem().string();
    std::ofstream ofs(path);
    if (!ofs.is_open())
        return false;
    ofs << doc.toJson().dump(2);
    ofs.close();
    filePath = path;
    doc.dirty = false;
    ++revision;
    if (manager)
        manager->onParticleAssetSaved(path);
    return true;
}

void PanelParticle::setPreviewPlaying(bool playing)
{
    isPlaying = playing;
    if (playing && manager)
    {
        currentTime = 0.0f;
        const bool gameRunning = manager->panelGame &&
                                 manager->panelGame->getPlayState() != GamePlayState::Stopped;
        if (!gameRunning && !manager->particlePreviewActive)
        {
            manager->setParticlePreviewEnabled(true);
            manager->updateParticlePreview(0.0f);
        }
        manager->restartParticlePreview();
    }
}

void PanelParticle::setPreviewTime(float time)
{
    currentTime = std::max(0.0f, std::min(time, doc.duration));
}

std::string PanelParticle::resolveAssetPath(const std::string &path) const
{
    if (path.empty() || !manager || manager->projectPath.empty())
        return path;
    std::error_code ec;
    fs::path p(path);
    if (p.is_absolute())
        return fs::exists(p, ec) ? p.string() : path;
    const fs::path base(manager->projectPath.c_str());
    fs::path candidates[2] = { base / path, base / "Assets" / path };
    for (const fs::path &c : candidates)
        if (fs::exists(c, ec))
            return c.string();
    return path;
}

// ===========================================================================
// Standalone particle conversion helpers
// ===========================================================================

bool loadParticleDocFromFile(const std::string& path, ParticleDoc& out)
{
    std::ifstream ifs(path);
    if (!ifs.is_open())
        return false;
    try
    {
        json j = json::parse(ifs);
        out.fromJson(j);
        out.dirty = false;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::vector<kParticle> buildParticleRuntimeEmitters(
    const ParticleDoc& doc,
    const std::function<std::string(const std::string&)>& resolveMeshPath,
    const std::function<std::string(const std::string&)>& resolveAudioPath)
{
    std::vector<kParticle> out;
    out.reserve(doc.emitters.size());
    for (const ParticleEmitterDef &e : doc.emitters)
    {
        kParticle p;
        p.uuid = e.uuid.empty() ? particleGenerateUuid() : e.uuid;
        p.name = e.name;
        p.isActive = e.active;
        p.looping = doc.looping;
        p.duration = doc.duration;
        p.startTime = e.startTime;
        p.endTime = e.endTime;
        p.forever = e.forever;
        p.prewarm = e.prewarm;
        p.preEmitCount = e.preEmitCount;
        p.bursts = e.bursts;
        p.maxParticles = e.maxParticles;
        p.emissionRate = e.emissionRate;
        p.lifetime = e.lifetime;
        p.lifetimeVar = e.lifetimeVar;
        p.gravityScale = e.gravityScale;
        p.startVelocity = e.startVelocity;
        p.startSpeed = e.speed;
        p.speedVar = e.speedVar;
        p.velocityVariance = e.velocityVariance;
        p.colorStart = e.colorStart;
        p.colorEnd = e.colorEnd;
        p.sizeStart = e.sizeStart;
        p.sizeEnd = e.sizeEnd;
        p.startRotation = e.startRotation;
        p.rotationVar = e.rotationVar;
        p.angularVelocity = e.angularVelocity;
        p.angularVelocityVar = e.angularVelocityVar;
        p.emissionShape = (kParticle::EmissionShape)(int)e.shape;
        p.shapeSize = e.shapeSize;
        p.shapeSurface = e.shapeSurface;
        p.localSpace = e.localSpace;
        p.physicsEnabled = e.physicsEnabled;
        p.physicsMass = e.physicsMass;
        p.physicsDrag = e.physicsDrag;
        p.collideGround = e.collideGround;
        p.groundY = e.groundY;
        p.bounce = e.bounce;
        p.friction = e.friction;
        p.affectors = e.affectors;
        for (const auto &k : e.sizeOverLifetime.keys)
            p.sizeOverLifetime.push_back({k.time, k.value});
        for (const auto &k : e.speedOverLifetime.keys)
            p.speedOverLifetime.push_back({k.time, k.value});
        for (const auto &k : e.colorOverLifetime.keys)
            p.colorOverLifetime.push_back({k.time, k.value});
        p.renderMode = (kParticle::RenderMode)(int)e.renderMode;
        p.blendMode = (kParticle::BlendMode)(int)e.blendMode;
        p.texturePath = e.spritePath;
        p.spriteColumns = e.spriteColumns;
        p.spriteRows = e.spriteRows;
        p.spriteFps = e.spriteFps;
        p.spriteAnimate = e.spriteAnimate;
        p.spriteRandomFrame = e.spriteRandomFrame;
        p.spriteCropEnabled = e.spriteCropEnabled;
        p.spriteCropRect = kVec4(e.spriteCropRect[0], e.spriteCropRect[1],
                                 e.spriteCropRect[2], e.spriteCropRect[3]);
        p.meshUuid = e.meshUuid;
        p.materialUuid = e.materialUuid;
        p.meshScale = e.meshScale;
        if (!e.meshUuid.empty() && resolveMeshPath)
        {
            const std::string resolved = resolveMeshPath(e.meshUuid);
            if (!resolved.empty())
                p.meshPath = resolved;
        }
        p.trailWidth = e.trailWidth;
        p.trailTime = e.trailTime;
        p.trailSegments = e.trailSegments;
        p.audioUuid = e.audioUuid;
        p.audioFile = e.audioPath;
        p.audioVolume = e.audioVolume;
        p.audioLoop = e.audioLoop;
        p.audioFadeIn = e.audioFadeIn;
        p.audioFadeOut = e.audioFadeOut;
        if (!e.audioUuid.empty() && resolveAudioPath)
        {
            const std::string resolved = resolveAudioPath(e.audioUuid);
            if (!resolved.empty())
                p.audioFile = resolved;
        }
        out.push_back(std::move(p));
    }
    return out;
}

std::vector<kParticle> PanelParticle::buildRuntimeEmitters() const
{
    return buildParticleRuntimeEmitters(
        doc,
        [this](const std::string &meshUuid) -> std::string
        {
            if (!manager)
                return {};
            auto it = manager->fileMap.find(meshUuid);
            if (it == manager->fileMap.end())
                return {};
            fs::path mp(it->second.path.c_str());
            if (mp.is_relative() && !manager->projectPath.empty())
                mp = fs::path(manager->projectPath.c_str()) / "Assets" / mp;
            return mp.string();
        },
        [this](const std::string &audioUuid) -> std::string
        {
            if (!manager)
                return {};
            std::error_code ec;
            const fs::path p = manager->resolveAudioAssetPath(audioUuid);
            return p.empty() ? std::string() : p.string();
        });
}

bool PanelParticle::attachToSelectedObject()
{
    if (!manager)
        return false;
    kObject *obj = manager->getActiveSelectedObject();
    if (!obj)
        return false;

    // Link the object to this .particle asset so the Inspector's "Edit Particle"
    // button opens it and future saves refresh the object's emitters.
    const kString assetUuid = manager->findAssetUuidByFilePath(filePath);
    if (!assetUuid.empty())
        manager->setObjectParticleAsset(obj->getUuid(), assetUuid);

    std::vector<kParticle> emitters = buildRuntimeEmitters();
    auto &particles = obj->getParticles();
    particles.clear();
    for (kParticle &p : emitters)
    {
        // Emitters are keyed by UUID in kParticleManager, so give each object's
        // copy a unique prefix when several objects share one asset.
        if (!assetUuid.empty())
            p.uuid = obj->getUuid() + "_" + p.uuid;
        obj->addParticle(p);
    }
    manager->projectSaved = false;
    manager->refreshWindowTitle();
    if (manager->panelHierarchy)
        manager->panelHierarchy->refreshList();
    return true;
}

void PanelParticle::addEmitter()
{
    ParticleEmitterDef e;
    e.name = "Emitter " + std::to_string(doc.emitters.size() + 1);
    e.startTime = doc.emitters.empty() ? 0.0f : doc.duration * 0.3f;
    e.endTime   = doc.duration;
    doc.emitters.push_back(e);
    selectedEmitter = (int)doc.emitters.size() - 1;
    markDirty();
}

int PanelParticle::addEmitterPublic(const std::string &name)
{
    addEmitter();
    if (!name.empty() && selectedEmitter >= 0 && selectedEmitter < (int)doc.emitters.size())
    {
        doc.emitters[selectedEmitter].name = name;
        markDirty();
    }
    return selectedEmitter;
}

bool PanelParticle::removeEmitterPublic(int index)
{
    if (index < 0 || index >= (int)doc.emitters.size())
        return false;
    removeEmitter(index);
    markDirty();
    return true;
}

void PanelParticle::removeEmitter(int index)
{
    if (index < 0 || index >= (int)doc.emitters.size()) return;
    doc.emitters.erase(doc.emitters.begin() + index);
    if (selectedEmitter >= (int)doc.emitters.size())
        selectedEmitter = (int)doc.emitters.size() - 1;
    markDirty();
}

void PanelParticle::duplicateEmitter(int index)
{
    if (index < 0 || index >= (int)doc.emitters.size()) return;
    ParticleEmitterDef e = doc.emitters[index];
    e.name += " (Copy)";
    doc.emitters.insert(doc.emitters.begin() + index + 1, e);
    selectedEmitter = index + 1;
    markDirty();
}

// ---------------------------------------------------------------------------
// Timeline coordinate helpers
// ---------------------------------------------------------------------------

float PanelParticle::timeToScreenX(float time, float originX, float width) const
{
    float visibleDuration = doc.duration / timelineZoom;
    float t = (time - timelineScroll) / visibleDuration;
    return originX + t * width;
}

float PanelParticle::screenXToTime(float sx, float originX, float width) const
{
    float visibleDuration = doc.duration / timelineZoom;
    float t = (sx - originX) / width;
    return timelineScroll + t * visibleDuration;
}

// ---------------------------------------------------------------------------
// Toolbar
// ---------------------------------------------------------------------------

void PanelParticle::drawToolbar()
{
    if (ImGui::Button("New"))          { newDoc(); }
    ImGui::SameLine();
    if (ImGui::Button("Save"))         { saveDoc(); }
    ImGui::SameLine();
    if (ImGui::Button("Save As..."))   { saveDocAs(); }
    ImGui::SameLine();
    if (ImGui::Button("Attach to Selected"))
    {
        if (!attachToSelectedObject())
            ImGui::OpenPopup("##NoParticleTarget");
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Copies this document's emitters onto the selected scene object as particle components.");
    ImGui::SameLine();

    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    if (isPlaying)
    {
        if (ImGui::Button("Stop")) setPreviewPlaying(false);
    }
    else
    {
        if (ImGui::Button("Play")) setPreviewPlaying(true);
    }
    ImGui::SameLine();
    ImGui::Checkbox("Loop", &loopPlayback);
    ImGui::SameLine();

    ImGui::Text("Time: %.2f / %.2f", currentTime, doc.duration);
    ImGui::SameLine();

    ImGui::SetNextItemWidth(100);
    ImGui::SliderFloat("Zoom", &timelineZoom, 0.25f, 4.0f, "%.2f");

    ImGui::Separator();

    // The system name follows the asset file name and is not edited here.
    if (!filePath.empty())
    {
        ImGui::TextUnformatted(fs::path(filePath).filename().string().c_str());
        ImGui::SameLine();
    }
    ImGui::SetNextItemWidth(100);
    if (ImGui::InputFloat("Duration", &doc.duration, 0.5f, 1.0f, "%.1f"))
    {
        if (doc.duration < 1.0f) doc.duration = 1.0f;
        markDirty();
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Looping", &doc.looping)) markDirty();

    ImGui::Separator();
}

// ---------------------------------------------------------------------------
// Preview viewport
// ---------------------------------------------------------------------------

void PanelParticle::drawPreviewViewport()
{
    if (!manager)
        return;

    const float availW = ImGui::GetContentRegionAvail().x;
    const float availH = ImGui::GetContentRegionAvail().y;

    // Height of the preview viewport. When the user has not dragged the splitter
    // (previewViewportHeight == 0) it follows the automatic default; otherwise the
    // user-chosen height is used, clamped so the timeline/detail panels stay usable.
    const float autoH = std::min(260.0f, std::max(170.0f, availH * 0.36f));
    const float minPreviewH = 120.0f;
    const float maxPreviewH = std::max(minPreviewH, availH - 90.0f);
    const float previewH = std::clamp(previewViewportHeight > 0.0f ? previewViewportHeight : autoH,
                                      minPreviewH, maxPreviewH);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("##ParticlePreviewViewport", ImVec2(availW, previewH), true,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();

    ImVec2 size = ImGui::GetContentRegionAvail();
    previewWidth = (int)size.x;
    previewHeight = (int)size.y;

    const bool previewMode = manager->particlePreviewActive;
    bool showing = false;
    if (previewMode && manager->particleRenderer && manager->previewWorld && manager->previewCamera &&
        size.x > 1.0f && size.y > 1.0f)
    {
        ImTextureRef tex_ref((ImTextureID)(uintptr_t)manager->particleRenderer->getFboTexture());
        ImGui::Image(tex_ref, ImVec2(size.x, size.y), ImVec2(0, 1), ImVec2(1, 0));
        showing = true;
    }
    else
    {
        ImGui::SetCursorPos(ImVec2(16.0f, 16.0f));
        ImGui::TextUnformatted("Particle preview");
        ImGui::TextWrapped("Enter Particle Preview to render the effect in this window.");
        if (ImGui::Button("Show Preview"))
        {
            manager->setParticlePreviewEnabled(true);
            manager->updateParticlePreview(0.0f);
            if (!isPlaying)
                setPreviewPlaying(true);
        }
    }

    if (showing && manager->previewCamera)
    {
        const bool hovered = ImGui::IsWindowHovered();
        if (hovered && ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            manager->previewCamDragging = true;
            ImVec2 delta = ImGui::GetIO().MouseDelta;
            manager->previewCamYaw -= delta.x * 0.3f;
            manager->previewCamPitch += delta.y * 0.3f;
            manager->previewCamPitch = std::clamp(manager->previewCamPitch, -89.0f, 89.0f);
            float pr = glm::radians(manager->previewCamPitch);
            float yr = glm::radians(manager->previewCamYaw);
            kVec3 camDir(std::cos(pr) * std::sin(yr), std::sin(pr), std::cos(pr) * std::cos(yr));
            manager->previewCamera->setPosition(manager->previewCamPivot + camDir * manager->previewCamDist);
            manager->previewCamera->setLookAt(manager->previewCamPivot);
        }
        else
        {
            manager->previewCamDragging = false;
        }
        float wheel = hovered ? ImGui::GetIO().MouseWheel : 0.0f;
        if (wheel != 0.0f)
        {
            manager->previewCamDist -= wheel * 0.5f;
            manager->previewCamDist = std::max(0.5f, std::min(manager->previewCamDist, 500.0f));
            float pr = glm::radians(manager->previewCamPitch);
            float yr = glm::radians(manager->previewCamYaw);
            kVec3 camDir(std::cos(pr) * std::sin(yr), std::sin(pr), std::cos(pr) * std::cos(yr));
            manager->previewCamera->setPosition(manager->previewCamPivot + camDir * manager->previewCamDist);
            manager->previewCamera->setLookAt(manager->previewCamPivot);
        }
    }

    ImGui::EndChild();

    // --- Resize splitter ---------------------------------------------------
    // Draggable grip under the preview viewport: drag vertically to resize the
    // preview (the FBO follows previewWidth/previewHeight automatically),
    // double-click to restore the automatic height.
    ImGui::PushID("PreviewSplitter");
    ImGui::InvisibleButton("##grip", ImVec2(std::max(availW, 1.0f), 8.0f));
    const bool splitterHovered = ImGui::IsItemHovered();
    const bool splitterActive  = ImGui::IsItemActive();
    if (splitterHovered || splitterActive)
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    if (splitterHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
    {
        previewViewportHeight = 0.0f; // back to the automatic height
    }
    else if (splitterActive)
    {
        previewViewportHeight = std::clamp(previewH + ImGui::GetIO().MouseDelta.y,
                                           minPreviewH, maxPreviewH);
    }
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 gmin = ImGui::GetItemRectMin();
        const ImVec2 gmax = ImGui::GetItemRectMax();
        const float  midY = (gmin.y + gmax.y) * 0.5f;
        const float  midX = (gmin.x + gmax.x) * 0.5f;
        const ImU32  gripCol = (splitterHovered || splitterActive)
                                   ? IM_COL32(150, 185, 255, 255)
                                   : IM_COL32(110, 110, 110, 180);
        dl->AddLine(ImVec2(gmin.x, midY), ImVec2(gmax.x, midY), gripCol, 1.0f);
        dl->AddRectFilled(ImVec2(midX - 24.0f, midY - 2.0f),
                          ImVec2(midX + 24.0f, midY + 2.0f), gripCol, 2.0f);
    }
    if (splitterHovered && !splitterActive)
        ImGui::SetTooltip("Drag to resize the preview (double-click to reset)");
    ImGui::PopID();
}

// ---------------------------------------------------------------------------
// Timeline
// ---------------------------------------------------------------------------

void PanelParticle::drawTimeline()
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 cursor = ImGui::GetCursorScreenPos();
    float availW = ImGui::GetContentRegionAvail().x;
    int numRows = doc.emitters.empty() ? 1 : (int)doc.emitters.size();
    float totalH = TIMELINE_HEADER_H + (float)numRows * EMITTER_ROW_H + 40;

    // Background
    ImVec2 tlSize(availW, totalH);
    dl->AddRectFilled(cursor, ImVec2(cursor.x + tlSize.x, cursor.y + tlSize.y), IM_COL32(30,30,30,255));

    // --- Time ruler ---
    ImVec2 rulerOrigin = cursor;
    float visibleDuration = doc.duration / timelineZoom;

    dl->AddRectFilled(rulerOrigin, ImVec2(rulerOrigin.x + availW, rulerOrigin.y + TIMELINE_HEADER_H), IM_COL32(45,45,45,255));

    // Draw tick marks
    float tickInterval = 1.0f;
    if (visibleDuration > 20.0f) tickInterval = 5.0f;
    if (visibleDuration > 60.0f) tickInterval = 10.0f;
    if (visibleDuration < 2.0f)  tickInterval = 0.25f;

    float firstTick = std::ceil(timelineScroll / tickInterval) * tickInterval;
    for (float t = firstTick; t <= timelineScroll + visibleDuration; t += tickInterval)
    {
        float sx = timeToScreenX(t, rulerOrigin.x, availW);
        if (sx < rulerOrigin.x + LABEL_W) continue;
        dl->AddLine(ImVec2(sx, rulerOrigin.y), ImVec2(sx, rulerOrigin.y + TIMELINE_HEADER_H),
                    IM_COL32(100,100,100,150));
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", t);
        dl->AddText(ImVec2(sx + 2, rulerOrigin.y + 4), IM_COL32(200,200,200,255), buf);
    }

    // --- Playback cursor ---
    float cursorX = timeToScreenX(currentTime, rulerOrigin.x, availW);
    if (cursorX >= rulerOrigin.x && cursorX <= rulerOrigin.x + availW)
    {
        dl->AddLine(ImVec2(cursorX, rulerOrigin.y), ImVec2(cursorX, cursor.y + totalH),
                    IM_COL32(255, 80, 80, 255), 2.0f);
    }

    // --- Emitter rows ---
    float rowY = rulerOrigin.y + TIMELINE_HEADER_H;
    ImGui::SetCursorScreenPos(ImVec2(rulerOrigin.x, rowY));

    dl->AddRectFilled(ImVec2(rulerOrigin.x, rowY),
                      ImVec2(rulerOrigin.x + LABEL_W, rowY + totalH - TIMELINE_HEADER_H),
                      IM_COL32(38,38,38,255));

    for (int i = 0; i < (int)doc.emitters.size(); ++i)
    {
        ParticleEmitterDef& e = doc.emitters[i];
        ImVec2 rowOrigin(rulerOrigin.x, rowY + (float)i * EMITTER_ROW_H);

        if (i == selectedEmitter)
            dl->AddRectFilled(rowOrigin, ImVec2(rowOrigin.x + availW, rowOrigin.y + EMITTER_ROW_H), IM_COL32(60,60,80,180));

        // Label
        ImGui::SetCursorScreenPos(ImVec2(rowOrigin.x + 4, rowOrigin.y + 4));
        ImGui::PushID(i);
        ImGui::SetNextItemWidth(LABEL_W - 12);
        char nameBuf[128];
        strncpy_s(nameBuf, sizeof(nameBuf), e.name.c_str(), _TRUNCATE);
        if (ImGui::InputText("##name", nameBuf, sizeof(nameBuf)))
        {
            e.name = nameBuf;
            markDirty();
        }

        // Emitter bar on timeline
        float barX1 = timeToScreenX(e.startTime, rulerOrigin.x, availW);
        float barX2 = timeToScreenX(e.endTime, rulerOrigin.x, availW);

        float clipX1 = barX1;
        float clipX2 = barX2;
        if (clipX1 < rulerOrigin.x + LABEL_W) clipX1 = rulerOrigin.x + LABEL_W;
        if (clipX2 > rulerOrigin.x + availW)  clipX2 = rulerOrigin.x + availW;

        if (clipX2 > clipX1)
        {
            ImU32 barCol = (i == selectedEmitter) ? IM_COL32(100, 180, 255, 200) : IM_COL32(70, 130, 200, 180);
            float barH = EMITTER_ROW_H - 8;
            dl->AddRectFilled(ImVec2(clipX1, rowOrigin.y + 4), ImVec2(clipX2, rowOrigin.y + 4 + barH), barCol);

            if (e.forever)
            {
                dl->AddTriangleFilled(
                    ImVec2(clipX2 - 8, rowOrigin.y + 4),
                    ImVec2(clipX2, rowOrigin.y + 4 + barH * 0.5f),
                    ImVec2(clipX2 - 8, rowOrigin.y + 4 + barH),
                    IM_COL32(255,255,255,200));
            }

            char lbl[64];
            snprintf(lbl, sizeof(lbl), "%s (%.1f-%.1f)", e.name.c_str(), e.startTime, e.endTime);
            dl->AddText(ImVec2(clipX1 + 4, rowOrigin.y + 4), IM_COL32(255,255,255,220), lbl);
        }

        // Click to select emitter
        ImGui::SetCursorScreenPos(rowOrigin);
        ImGui::InvisibleButton("##emitterrow", ImVec2(availW, EMITTER_ROW_H));
        if (ImGui::IsItemClicked())
        {
            selectedEmitter = i;
            float mx = ImGui::GetIO().MousePos.x;
            if (mx > rulerOrigin.x + LABEL_W)
                currentTime = screenXToTime(mx, rulerOrigin.x, availW);
        }

        if (ImGui::BeginPopupContextItem("##emitterctx"))
        {
            if (ImGui::MenuItem("Duplicate")) duplicateEmitter(i);
            if (ImGui::MenuItem("Remove"))    removeEmitter(i);
            ImGui::EndPopup();
        }

        ImGui::PopID();
    }

    // --- Add emitter button ---
    float addY = rowY + (float)doc.emitters.size() * EMITTER_ROW_H;
    ImGui::SetCursorScreenPos(ImVec2(rulerOrigin.x + 4, addY + 4));
    if (ImGui::Button("+ Add Emitter", ImVec2(140, 24)))
        addEmitter();

    // --- Timeline click/drag for playhead ---
    ImGui::SetCursorScreenPos(rulerOrigin);
    ImGui::InvisibleButton("##timelinebg", ImVec2(availW, totalH));
    if (ImGui::IsItemHovered() && ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        float mx = ImGui::GetIO().MousePos.x;
        if (mx > rulerOrigin.x + LABEL_W)
        {
            float t = screenXToTime(mx, rulerOrigin.x, availW);
            if (t < 0.0f) t = 0.0f;
            if (t > doc.duration) t = doc.duration;
            currentTime = t;
        }
    }

    // Scroll wheel zoom/scroll
    if (ImGui::IsItemHovered())
    {
        float wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0.0f)
        {
            if (ImGui::GetIO().KeyCtrl)
            {
                timelineZoom += wheel * 0.25f;
                if (timelineZoom < 0.25f) timelineZoom = 0.25f;
                if (timelineZoom > 4.0f) timelineZoom = 4.0f;
            }
            else
            {
                timelineScroll += wheel * visibleDuration * 0.1f;
                if (timelineScroll < 0.0f) timelineScroll = 0.0f;
            }
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(rulerOrigin.x, addY + 40));
}

// ---------------------------------------------------------------------------
// Emitter detail panel
// ---------------------------------------------------------------------------

void PanelParticle::drawEmitterDetail()
{
    if (selectedEmitter < 0 || selectedEmitter >= (int)doc.emitters.size())
    {
        ImGui::TextDisabled("Select an emitter from the timeline to edit its properties.");
        return;
    }

    ParticleEmitterDef& e = doc.emitters[selectedEmitter];

    // ---- Emitter / timing -------------------------------------------------
    // NOTE: CollapsingHeader does NOT push an ID scope, so every widget inside
    // every section below lives in the window's root ID scope. Each section is
    // therefore wrapped in its own PushID()/PopID() so identical labels across
    // sections (e.g. "T", "Value", "X", "+ Add Key") cannot collide.
    if (ImGui::CollapsingHeader("Emitter", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::PushID("EmitterSection");
        char nameBuf[128];
        strncpy_s(nameBuf, sizeof(nameBuf), e.name.c_str(), _TRUNCATE);
        ImGui::SetNextItemWidth(200);
        // "Name##EmitterName" keeps this emitter field's ID distinct from the
        // document name field in the toolbar ("Name##SystemName").
        if (ImGui::InputText("Name##EmitterName", nameBuf, sizeof(nameBuf)))
        {
            e.name = nameBuf;
            markDirty();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Active", &e.active)) markDirty();

        ImGui::SetNextItemWidth(120);
        if (ImGui::InputFloat("Start Time", &e.startTime, 0.1f, 1.0f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputFloat("End Time", &e.endTime, 0.1f, 1.0f, "%.2f")) markDirty();
        ImGui::SameLine();
        if (ImGui::Checkbox("Forever", &e.forever)) markDirty();

        ImGui::SetNextItemWidth(120);
        if (ImGui::InputFloat("Pre-warm (s)", &e.prewarm, 0.1f, 0.5f, "%.2f")) markDirty();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Seconds simulated before playback starts so the effect begins pre-loaded.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Pre-emit", &e.preEmitCount, 1, 10)) markDirty();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Particles emitted instantly when the emitter starts.");
        ImGui::PopID(); // EmitterSection
    }

    // ---- Emission ---------------------------------------------------------
    if (ImGui::CollapsingHeader("Emission", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::PushID("EmissionSection");
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Rate (particles/s)", &e.emissionRate, 1.0f, 10.0f, "%.0f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputInt("Max Particles", &e.maxParticles, 10, 100)) markDirty();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Lifetime (s)", &e.lifetime, 0.1f, 1.0f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Lifetime Var", &e.lifetimeVar, 0.1f, 0.5f, "%.2f")) markDirty();

        int space = e.localSpace ? 1 : 0;
        static const char *spaces[] = { "World", "Local (follow emitter)" };
        ImGui::SetNextItemWidth(200);
        if (ImGui::Combo("Simulation Space", &space, spaces, 2))
        {
            e.localSpace = (space == 1);
            markDirty();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Local keeps particles attached to the emitter's position and rotation.");

        ImGui::Separator();
        ImGui::TextUnformatted("Bursts (one-shot emission per cycle)");
        int delBurst = -1;
        for (int i = 0; i < (int)e.bursts.size(); ++i)
        {
            ImGui::PushID(3000 + i);
            ImGui::SetNextItemWidth(80);
            bool chg = ImGui::InputFloat("Time", &e.bursts[i].time, 0.1f, 0.5f, "%.2f");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(80);
            chg |= ImGui::InputInt("Count", &e.bursts[i].count, 1, 10);
            ImGui::SameLine();
            if (ImGui::Button("X")) delBurst = i;
            if (chg) markDirty();
            ImGui::PopID();
        }
        if (delBurst >= 0) { e.bursts.erase(e.bursts.begin() + delBurst); markDirty(); }
        if (ImGui::Button("+ Add Burst"))
        {
            e.bursts.push_back({0.0f, 10});
            markDirty();
        }
        ImGui::PopID(); // EmissionSection
    }

    // ---- Velocity ---------------------------------------------------------
    if (ImGui::CollapsingHeader("Velocity", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::PushID("VelocitySection");
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Speed", &e.speed, 0.1f, 1.0f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Speed Var", &e.speedVar, 0.05f, 0.2f, "%.2f")) markDirty();
        ImGui::SetNextItemWidth(300);
        if (ImGui::SliderFloat3("Direction", &e.startVelocity[0], -1.0f, 1.0f)) markDirty();
        ImGui::SetNextItemWidth(300);
        if (ImGui::SliderFloat3("Velocity Variance", &e.velocityVariance[0], 0.0f, 2.0f)) markDirty();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Gravity Scale", &e.gravityScale, 0.1f, 1.0f, "%.2f")) markDirty();

        ImGui::Separator();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Start Rotation (deg)", &e.startRotation, 1.0f, 15.0f, "%.1f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Rotation Var", &e.rotationVar, 1.0f, 15.0f, "%.1f")) markDirty();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Angular Velocity", &e.angularVelocity, 1.0f, 15.0f, "%.1f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Angular Var", &e.angularVelocityVar, 1.0f, 15.0f, "%.1f")) markDirty();
        ImGui::PopID(); // VelocitySection
    }

    // ---- Emission shape ---------------------------------------------------
    if (ImGui::CollapsingHeader("Emission Shape", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::PushID("EmissionShapeSection");
        static const char* shapes[] = { "Point", "Sphere", "Cone", "Box", "Hemisphere", "Circle", "Ring", "Line", "Cylinder" };
        int curShape = (int)e.shape;
        ImGui::SetNextItemWidth(150);
        if (ImGui::Combo("Shape", &curShape, shapes, IM_ARRAYSIZE(shapes)))
        {
            e.shape = (ParticleEmitShape)curShape;
            markDirty();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Surface", &e.shapeSurface)) markDirty();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Emit from the shape's surface instead of its volume (visible: sphere, hemisphere, cone, box, circle, cylinder).");
        ImGui::SetNextItemWidth(300);
        if (ImGui::SliderFloat3("Shape Size", &e.shapeSize[0], 0.01f, 10.0f)) markDirty();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Point: unused. Sphere/Hemisphere/Circle: radius. Ring: radius (x) and thickness (y). Line: half-length (x). Cylinder: radius (x) and half-height (y). Box: half extents. Cone: radius (x) and height (y).");
        ImGui::PopID(); // EmissionShapeSection
    }

    // ---- Visual / rendering ----------------------------------------------
    if (ImGui::CollapsingHeader("Visual & Rendering", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::PushID("VisualSection");
        ImGui::ColorEdit4("Start Color", &e.colorStart[0], ImGuiColorEditFlags_Float);
        if (ImGui::IsItemEdited()) markDirty();
        ImGui::ColorEdit4("End Color", &e.colorEnd[0], ImGuiColorEditFlags_Float);
        if (ImGui::IsItemEdited()) markDirty();

        ImGui::SetNextItemWidth(150);
        if (ImGui::SliderFloat("Start Size", &e.sizeStart, 0.01f, 5.0f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::SliderFloat("End Size", &e.sizeEnd, 0.0f, 5.0f, "%.2f")) markDirty();

        static const char *modes[] = { "Billboard", "Mesh", "Trail" };
        int rm = (int)e.renderMode;
        ImGui::SetNextItemWidth(150);
        if (ImGui::Combo("Render Mode", &rm, modes, 3))
        {
            e.renderMode = (ParticleRenderMode)rm;
            markDirty();
        }
        ImGui::SameLine();
        static const char *blends[] = { "Alpha", "Additive" };
        int bm = (int)e.blendMode;
        ImGui::SetNextItemWidth(150);
        if (ImGui::Combo("Blend", &bm, blends, 2))
        {
            e.blendMode = (ParticleBlendMode)bm;
            markDirty();
        }

        if (e.renderMode != ParticleRenderMode::Mesh)
        {
            // Sprite texture picker (image assets) + free-form path input.
            char spriteBuf[512];
            strncpy_s(spriteBuf, sizeof(spriteBuf), e.spritePath.c_str(), _TRUNCATE);
            ImGui::SetNextItemWidth(300);
            if (ImGui::InputText("Sprite Texture", spriteBuf, sizeof(spriteBuf)))
            {
                e.spritePath = spriteBuf;
                markDirty();
            }
            if (manager)
            {
                std::string currentLabel = e.spritePath.empty() ? "(pick an image asset)" : fs::path(e.spritePath).filename().string();
                ImGui::SameLine();
                ImGui::SetNextItemWidth(220);
                if (ImGui::BeginCombo("##SpritePick", currentLabel.c_str()))
                {
                    if (ImGui::Selectable("(none)", e.spritePath.empty()))
                    {
                        e.spritePath.clear();
                        markDirty();
                    }
                    for (auto &kv : manager->fileMap)
                    {
                        if (kv.second.type != "image") continue;
                        std::string label = fs::path(kv.second.path).filename().string() + "##img" + kv.first;
                        if (ImGui::Selectable(label.c_str(), e.spritePath == kv.second.path))
                        {
                            e.spritePath = kv.second.path;
                            markDirty();
                        }
                    }
                    ImGui::EndCombo();
                }
            }

            ImGui::SetNextItemWidth(100);
            if (ImGui::InputInt("Columns", &e.spriteColumns, 1, 8)) markDirty();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            if (ImGui::InputInt("Rows", &e.spriteRows, 1, 8)) markDirty();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            if (ImGui::InputFloat("FPS", &e.spriteFps, 1.0f, 5.0f, "%.1f")) markDirty();
            ImGui::SameLine();
            if (ImGui::Checkbox("Animate", &e.spriteAnimate)) markDirty();
            ImGui::SameLine();
            if (ImGui::Checkbox("Random Start", &e.spriteRandomFrame)) markDirty();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Animate steps through Columns x Rows over the particle's lifetime; Random Start picks a random starting frame per particle.");

            // Optional sprite-sheet crop: select a sub-rectangle of the texture
            // with an interactive box (same control as the UI editor's image
            // crop). Columns x Rows are laid out inside the selected region.
            if (!e.spritePath.empty())
            {
                if (ImGui::Checkbox("Crop Sprite Sheet", &e.spriteCropEnabled))
                    markDirty();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Limit the sprite sheet to a rectangular region of the texture. Columns x Rows are then laid out inside the crop box.");
                if (e.spriteCropEnabled)
                {
                    normalizeCropRect(e.spriteCropRect);
                    ImVec2 texSize(0.0f, 0.0f);
                    const uint32_t previewTex = particleSpritePreviewTexture(manager, e.spritePath, texSize);
                    ImGui::PushID("SpriteCrop");
                    if (drawParticleSpriteCropControls(previewTex, texSize, e.spriteCropRect))
                        markDirty();
                    ImGui::PopID();
                }
            }
        }
        else
        {
            // Mesh particle settings.
            char meshBuf[256];
            strncpy_s(meshBuf, sizeof(meshBuf), e.meshUuid.c_str(), _TRUNCATE);
            ImGui::SetNextItemWidth(300);
            if (ImGui::InputText("Mesh UUID", meshBuf, sizeof(meshBuf)))
            {
                e.meshUuid = meshBuf;
                markDirty();
            }
            if (manager)
            {
                std::string currentLabel = e.meshUuid.empty() ? "(pick a mesh asset)" : e.meshUuid;
                ImGui::SameLine();
                if (ImGui::BeginCombo("##MeshPick", currentLabel.c_str()))
                {
                    for (auto &kv : manager->fileMap)
                    {
                        if (kv.second.type != "mesh") continue;
                        std::string label = fs::path(kv.second.path).filename().string() + "##mesh" + kv.first;
                        if (ImGui::Selectable(label.c_str(), e.meshUuid == kv.first))
                        {
                            e.meshUuid = kv.first;
                            markDirty();
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            ImGui::SetNextItemWidth(150);
            if (ImGui::InputFloat("Mesh Scale", &e.meshScale, 0.1f, 1.0f, "%.2f")) markDirty();
        }

        if (e.renderMode == ParticleRenderMode::Trail)
        {
            ImGui::SetNextItemWidth(120);
            if (ImGui::InputFloat("Trail Width", &e.trailWidth, 0.01f, 0.05f, "%.3f")) markDirty();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            if (ImGui::InputFloat("Trail Time", &e.trailTime, 0.05f, 0.1f, "%.2f")) markDirty();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            if (ImGui::InputInt("Trail Points", &e.trailSegments, 1, 4)) markDirty();
        }
        ImGui::PopID(); // VisualSection
    }

    // ---- Physics ----------------------------------------------------------
    if (ImGui::CollapsingHeader("Physics"))
    {
        ImGui::PushID("PhysicsSection");
        if (ImGui::Checkbox("Enable Physics", &e.physicsEnabled)) markDirty();
        ImGui::BeginDisabled(!e.physicsEnabled);
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Mass", &e.physicsMass, 0.01f, 0.1f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::InputFloat("Drag", &e.physicsDrag, 0.01f, 0.1f, "%.2f")) markDirty();
        ImGui::EndDisabled();

        if (ImGui::Checkbox("Collide with Ground", &e.collideGround)) markDirty();
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputFloat("Ground Y", &e.groundY, 0.1f, 0.5f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(100);
        if (ImGui::SliderFloat("Bounce", &e.bounce, 0.0f, 1.0f, "%.2f")) markDirty();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(100);
        if (ImGui::SliderFloat("Friction", &e.friction, 0.0f, 1.0f, "%.2f")) markDirty();
        ImGui::PopID(); // PhysicsSection
    }

    // ---- Affectors --------------------------------------------------------
    if (ImGui::CollapsingHeader("Affectors"))
    {
        ImGui::PushID("AffectorsSection");
        static const char *affTypes[] = { "Gravity", "Drag", "Wind", "Vortex", "Attractor", "Repulsor", "Turbulence" };
        int delAff = -1;
        for (int i = 0; i < (int)e.affectors.size(); ++i)
        {
            kParticle::Affector &a = e.affectors[i];
            ImGui::PushID(4000 + i);
            bool chg = ImGui::Checkbox("##affen", &a.enabled);
            ImGui::SameLine();
            int type = (int)a.type;
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("##afftype", &type, affTypes, IM_ARRAYSIZE(affTypes)))
            {
                a.type = (kParticle::AffectorType)type;
                chg = true;
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90);
            if (ImGui::InputFloat("Strength", &a.strength, 0.1f, 1.0f, "%.2f")) chg = true;

            const bool usesVector = a.type != kParticle::AffectorType::Drag;
            if (a.type == kParticle::AffectorType::Gravity)
            {
                ImGui::SetNextItemWidth(300);
                if (ImGui::SliderFloat3("Gravity", &a.vector[0], -20.0f, 20.0f)) chg = true;
            }
            else if (a.type == kParticle::AffectorType::Vortex)
            {
                ImGui::SetNextItemWidth(300);
                if (ImGui::SliderFloat3("Axis", &a.vector[0], -1.0f, 1.0f)) chg = true;
            }
            else if (usesVector)
            {
                ImGui::SetNextItemWidth(300);
                if (ImGui::SliderFloat3(a.type == kParticle::AffectorType::Turbulence ? "Direction" : "Position/Direction",
                                        &a.vector[0], -10.0f, 10.0f)) chg = true;
            }
            if (a.type == kParticle::AffectorType::Attractor || a.type == kParticle::AffectorType::Repulsor ||
                a.type == kParticle::AffectorType::Vortex)
            {
                ImGui::SetNextItemWidth(120);
                if (ImGui::InputFloat("Radius", &a.radius, 0.1f, 0.5f, "%.2f")) chg = true;
            }
            if (a.type == kParticle::AffectorType::Turbulence)
            {
                ImGui::SetNextItemWidth(120);
                if (ImGui::InputFloat("Frequency", &a.frequency, 0.1f, 0.5f, "%.2f")) chg = true;
            }
            ImGui::SameLine();
            if (ImGui::Button("X")) delAff = i;
            if (chg) markDirty();
            ImGui::PopID();
        }
        if (delAff >= 0) { e.affectors.erase(e.affectors.begin() + delAff); markDirty(); }
        if (ImGui::Button("+ Add Affector"))
        {
            kParticle::Affector a;
            e.affectors.push_back(a);
            markDirty();
        }
        ImGui::PopID(); // AffectorsSection
    }

    // ---- Curves -----------------------------------------------------------
    if (ImGui::CollapsingHeader("Size over Lifetime"))
    {
        ImGui::PushID("SizeCurveSection");
        auto& curve = e.sizeOverLifetime.keys;
        int delIdx = -1;
        for (int i = 0; i < (int)curve.size(); ++i)
        {
            ImGui::PushID(1000 + i);
            ImGui::SetNextItemWidth(80);
            bool chg = ImGui::SliderFloat("T", &curve[i].time, 0.0f, 1.0f, "%.2f");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            chg |= ImGui::SliderFloat("Value", &curve[i].value, 0.0f, 5.0f, "%.2f");
            ImGui::SameLine();
            if (ImGui::Button("X")) delIdx = i;
            if (chg) markDirty();
            ImGui::PopID();
        }
        if (delIdx >= 0) { curve.erase(curve.begin() + delIdx); markDirty(); }
        if (ImGui::Button("+ Add Key")) { curve.push_back({0.5f, 1.0f}); markDirty(); }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Multiplier applied to the start/end size at each normalised lifetime.");
        ImGui::PopID(); // SizeCurveSection
    }

    if (ImGui::CollapsingHeader("Color over Lifetime"))
    {
        ImGui::PushID("ColorCurveSection");
        auto& curve = e.colorOverLifetime.keys;
        int delIdx = -1;
        for (int i = 0; i < (int)curve.size(); ++i)
        {
            ImGui::PushID(5000 + i);
            ImGui::SetNextItemWidth(80);
            bool chg = ImGui::SliderFloat("T", &curve[i].time, 0.0f, 1.0f, "%.2f");
            ImGui::SameLine();
            chg |= ImGui::ColorEdit4("Color", &curve[i].value[0], ImGuiColorEditFlags_Float);
            ImGui::SameLine();
            if (ImGui::Button("X")) delIdx = i;
            if (chg) markDirty();
            ImGui::PopID();
        }
        if (delIdx >= 0) { curve.erase(curve.begin() + delIdx); markDirty(); }
        if (ImGui::Button("+ Add Key")) { curve.push_back({0.5f, e.colorStart}); markDirty(); }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Overrides the start/end colour blend when keys are present.");
        ImGui::PopID(); // ColorCurveSection
    }

    if (ImGui::CollapsingHeader("Speed over Lifetime"))
    {
        ImGui::PushID("SpeedCurveSection");
        auto& curve = e.speedOverLifetime.keys;
        int delIdx = -1;
        for (int i = 0; i < (int)curve.size(); ++i)
        {
            ImGui::PushID(2000 + i);
            ImGui::SetNextItemWidth(80);
            bool chg = ImGui::SliderFloat("T", &curve[i].time, 0.0f, 1.0f, "%.2f");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            chg |= ImGui::SliderFloat("Value", &curve[i].value, 0.0f, 5.0f, "%.2f");
            ImGui::SameLine();
            if (ImGui::Button("X")) delIdx = i;
            if (chg) markDirty();
            ImGui::PopID();
        }
        if (delIdx >= 0) { curve.erase(curve.begin() + delIdx); markDirty(); }
        if (ImGui::Button("+ Add Key")) { curve.push_back({0.5f, 1.0f}); markDirty(); }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Multiplier applied to movement speed at each normalised lifetime.");
        ImGui::PopID(); // SpeedCurveSection
    }

    // ---- Audio -------------------------------------------------------------
    if (ImGui::CollapsingHeader("Audio"))
    {
        ImGui::PushID("ParticleAudioSection");
        if (!manager)
        {
            ImGui::TextDisabled("Open a project to assign a sound effect.");
        }
        else
        {
            std::vector<std::string> audioUuids = {""};
            std::vector<std::string> audioNames = {"(None)"};
            for (const auto &kv : manager->fileMap)
            {
                if (kv.second.type == "audio")
                {
                    audioUuids.push_back(kv.first);
                    audioNames.push_back(fs::path(kv.second.path).stem().string());
                }
            }
            std::vector<const char *> namePtrs;
            namePtrs.reserve(audioNames.size());
            for (auto &n : audioNames)
                namePtrs.push_back(n.c_str());

            int cur = 0;
            for (size_t i = 0; i < audioUuids.size(); ++i)
                if (audioUuids[i] == e.audioUuid)
                {
                    cur = (int)i;
                    break;
                }

            ImGui::SetNextItemWidth(260);
            if (ImGui::Combo("Sound Effect", &cur, namePtrs.data(), (int)namePtrs.size()))
            {
                e.audioUuid = audioUuids[cur];
                if (cur == 0)
                    e.audioPath.clear();
                else
                    e.audioPath = manager->resolveAudioAssetPath(e.audioUuid).string();
                markDirty();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Sound effect played when the emitter starts (and on each loop cycle).");

            ImGui::SetNextItemWidth(180);
            if (ImGui::SliderFloat("Volume", &e.audioVolume, 0.0f, 2.0f, "%.2f"))
                markDirty();
            ImGui::SameLine();
            if (ImGui::Checkbox("Loop Sound", &e.audioLoop))
                markDirty();

            ImGui::SetNextItemWidth(120);
            if (ImGui::InputFloat("Fade In (s)", &e.audioFadeIn, 0.05f, 0.25f, "%.2f"))
            {
                e.audioFadeIn = std::max(0.0f, e.audioFadeIn);
                markDirty();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            if (ImGui::InputFloat("Fade Out (s)", &e.audioFadeOut, 0.05f, 0.25f, "%.2f"))
            {
                e.audioFadeOut = std::max(0.0f, e.audioFadeOut);
                markDirty();
            }

            if (!e.audioUuid.empty())
            {
                const bool playing = manager->isAudioAssetPreviewPlaying() &&
                                     manager->audioPreviewAssetUuid == e.audioUuid;
                if (ImGui::Button(playing ? "Stop Preview" : "Preview Sound"))
                    manager->startAudioPreviewByUuid(e.audioUuid);
            }
        }
        ImGui::PopID(); // ParticleAudioSection
    }
}

// ---------------------------------------------------------------------------
// Main draw
// ---------------------------------------------------------------------------

void PanelParticle::draw(bool& isOpened)
{
    if (!isOpened)
    {
        previewWidth = 0;
        previewHeight = 0;
        return;
    }
    focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);

    ImGui::SetNextWindowSize(ImVec2(1000, 760), ImGuiCond_FirstUseEver);
    // Keep the ImGui window identity stable: the visible title changes when the
    // document name or dirty marker changes, but the "###ParticleEditor" suffix
    // makes ImGui hash only the suffix so the window ID never changes. Without
    // it, the first edit (appending " *") or a rename produces a new window ID
    // that is not associated with the current dock node, which made the docked
    // Particle Editor pop out into its own floating window.
    std::string visibleTitle = "Particle Editor";
    if (!doc.name.empty()) visibleTitle += " - " + doc.name;
    if (doc.dirty) visibleTitle += " *";
    std::string title = visibleTitle + "###ParticleEditor";

    if (!ImGui::Begin(title.c_str(), &isOpened))
    {
        ImGui::End();
        return;
    }

    drawToolbar();
    if (ImGui::BeginPopup("##NoParticleTarget"))
    {
        ImGui::TextUnformatted("Select a scene object first (Hierarchy or Viewport).");
        ImGui::EndPopup();
    }

    // The preview viewport (plus the toolbar above it) is pinned at the top of
    // the panel: it is laid out directly in the window, which itself never
    // scrolls. Only the region below the preview lives inside a scrolling child
    // window, so the timeline and the emitter properties scroll up/down while
    // the preview always stays visible.
    drawPreviewViewport();
    ImGui::Separator();

    // ImVec2(0, 0) makes the child fill exactly the remaining height below the
    // preview, so the parent window content never overflows (no outer scrollbar).
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("##ParticleEditorScroll", ImVec2(0.0f, 0.0f), false,
                      ImGuiWindowFlags_None);
    ImGui::PopStyleVar();

    drawTimeline();

    ImGui::Separator();
    ImGui::Text("Emitter Properties");
    ImGui::Separator();
    drawEmitterDetail();

    ImGui::EndChild();

    ImGui::End();

    if (isPlaying)
    {
        currentTime += ImGui::GetIO().DeltaTime;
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
}
