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
    j["mesh_scale"]     = meshScale;
    j["trail_width"]    = trailWidth;
    j["trail_time"]     = trailTime;
    j["trail_segments"] = trailSegments;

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
    meshScale = j.value("mesh_scale", 1.0f);
    trailWidth = j.value("trail_width", 0.05f);
    trailTime = j.value("trail_time", 0.3f);
    trailSegments = j.value("trail_segments", 8);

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

std::string PanelParticle::generateUuid()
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

void SDLCALL PanelParticle::saveParticleCallback(void* userdata, const char* const* filelist, int filter)
{
    if (!filelist || !filelist[0]) return;
    PanelParticle* self = static_cast<PanelParticle*>(userdata);
    std::string path = filelist[0];
    if (path.size() < 9 || path.substr(path.size() - 9) != ".particle")
        path += ".particle";

    self->doc.uuid = self->doc.uuid.empty() ? generateUuid() : self->doc.uuid;
    json j = self->doc.toJson();
    std::ofstream ofs(path);
    ofs << j.dump(2);
    self->filePath = path;
    self->doc.dirty = false;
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
    selectedEmitter = -1;
    currentTime = 0.0f;
    isPlaying = true;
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
    json j = doc.toJson();
    std::ofstream ofs(filePath);
    ofs << j.dump(2);
    doc.dirty = false;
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
    std::ofstream ofs(path);
    if (!ofs.is_open())
        return false;
    ofs << doc.toJson().dump(2);
    ofs.close();
    filePath = path;
    doc.dirty = false;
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
        if (!gameRunning && manager->activeMode == Manager::EditorMode::GameWorld)
        {
            manager->setEditorMode(Manager::EditorMode::ParticlePreview, filePath, ".particle");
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

std::vector<kParticle> PanelParticle::buildRuntimeEmitters() const
{
    std::vector<kParticle> out;
    out.reserve(doc.emitters.size());
    for (const ParticleEmitterDef &e : doc.emitters)
    {
        kParticle p;
        p.uuid = e.uuid.empty() ? generateUuid() : e.uuid;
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
        p.meshUuid = e.meshUuid;
        p.materialUuid = e.materialUuid;
        p.meshScale = e.meshScale;
        if (!e.meshUuid.empty() && manager)
        {
            auto it = manager->fileMap.find(e.meshUuid);
            if (it != manager->fileMap.end())
                p.meshPath = it->second.path;
        }
        p.trailWidth = e.trailWidth;
        p.trailTime = e.trailTime;
        p.trailSegments = e.trailSegments;
        out.push_back(std::move(p));
    }
    return out;
}

bool PanelParticle::attachToSelectedObject()
{
    if (!manager)
        return false;
    kObject *obj = manager->getActiveSelectedObject();
    if (!obj)
        return false;
    std::vector<kParticle> emitters = buildRuntimeEmitters();
    auto &particles = obj->getParticles();
    particles.clear();
    for (kParticle &p : emitters)
        obj->addParticle(p);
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

    char nameBuf[256];
    strncpy_s(nameBuf, sizeof(nameBuf), doc.name.c_str(), _TRUNCATE);
    ImGui::SetNextItemWidth(200);
    if (ImGui::InputText("Name", nameBuf, sizeof(nameBuf)))
    {
        doc.name = nameBuf;
        markDirty();
    }
    ImGui::SameLine();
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
    const float previewH = std::min(260.0f, std::max(170.0f, availH * 0.36f));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("##ParticlePreviewViewport", ImVec2(availW, previewH), true,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();

    ImVec2 size = ImGui::GetContentRegionAvail();
    previewWidth = (int)size.x;
    previewHeight = (int)size.y;

    const bool previewMode = manager->activeMode == Manager::EditorMode::ParticlePreview;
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
            manager->setEditorMode(Manager::EditorMode::ParticlePreview, filePath, ".particle");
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
    if (ImGui::CollapsingHeader("Emitter", ImGuiTreeNodeFlags_DefaultOpen))
    {
        char nameBuf[128];
        strncpy_s(nameBuf, sizeof(nameBuf), e.name.c_str(), _TRUNCATE);
        ImGui::SetNextItemWidth(200);
        if (ImGui::InputText("Name", nameBuf, sizeof(nameBuf)))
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
    }

    // ---- Emission ---------------------------------------------------------
    if (ImGui::CollapsingHeader("Emission", ImGuiTreeNodeFlags_DefaultOpen))
    {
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
    }

    // ---- Velocity ---------------------------------------------------------
    if (ImGui::CollapsingHeader("Velocity", ImGuiTreeNodeFlags_DefaultOpen))
    {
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
    }

    // ---- Emission shape ---------------------------------------------------
    if (ImGui::CollapsingHeader("Emission Shape", ImGuiTreeNodeFlags_DefaultOpen))
    {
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
    }

    // ---- Visual / rendering ----------------------------------------------
    if (ImGui::CollapsingHeader("Visual & Rendering", ImGuiTreeNodeFlags_DefaultOpen))
    {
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
    }

    // ---- Physics ----------------------------------------------------------
    if (ImGui::CollapsingHeader("Physics"))
    {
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
    }

    // ---- Affectors --------------------------------------------------------
    if (ImGui::CollapsingHeader("Affectors"))
    {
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
    }

    // ---- Curves -----------------------------------------------------------
    if (ImGui::CollapsingHeader("Size over Lifetime"))
    {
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
    }

    if (ImGui::CollapsingHeader("Color over Lifetime"))
    {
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
    }

    if (ImGui::CollapsingHeader("Speed over Lifetime"))
    {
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
    std::string title = "Particle Editor";
    if (!doc.name.empty()) title += " - " + doc.name;
    if (doc.dirty) title += " *";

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
    drawPreviewViewport();
    ImGui::Separator();
    drawTimeline();

    ImGui::Separator();
    ImGui::Text("Emitter Properties");
    ImGui::Separator();
    drawEmitterDetail();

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
