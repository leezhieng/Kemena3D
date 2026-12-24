#include "panel_mcp.h"
#include "kemena/kscriptbindings.h"

#include "mainmenu.h" // showPanel / pendingFocusWindow globals

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <unordered_map>

namespace
{
    std::string toLowerCopy(std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }

    std::string normalizeEndpoint(std::string endpoint)
    {
        if (endpoint.empty())
            endpoint = "/mcp";
        if (endpoint.front() != '/')
            endpoint.insert(endpoint.begin(), '/');
        while (endpoint.size() > 1 && endpoint.back() == '/')
            endpoint.pop_back();
        return endpoint;
    }

    std::string previewUrl(const std::string &host, int port, const std::string &endpoint)
    {
        std::string displayHost = host.empty() ? "127.0.0.1" : host;
        if (displayHost == "0.0.0.0")
            displayHost = "127.0.0.1";
        return "http://" + displayHost + ":" + std::to_string(port) +
               normalizeEndpoint(endpoint);
    }

    kVec4 statusColor(McpServerState state)
    {
        switch (state)
        {
        case McpServerState::Running:  return kVec4(0.42f, 0.85f, 0.45f, 1.0f);
        case McpServerState::Starting: return kVec4(0.95f, 0.75f, 0.30f, 1.0f);
        case McpServerState::Error:    return kVec4(1.00f, 0.35f, 0.35f, 1.0f);
        case McpServerState::Stopped:
        default:                       return kVec4(0.65f, 0.66f, 0.70f, 1.0f);
        }
    }

    // -----------------------------------------------------------------------
    // JSON / scene / script helpers shared by the MCP tool handlers.
    // -----------------------------------------------------------------------

    nlohmann::json vec3Json(const kVec3 &v)
    {
        return nlohmann::json::array({v.x, v.y, v.z});
    }

    bool readVec3(const nlohmann::json &value, kVec3 &out)
    {
        if (value.is_array() && value.size() >= 3)
        {
            if (!value[0].is_number() || !value[1].is_number() || !value[2].is_number())
                return false;
            out = kVec3(value[0].get<float>(), value[1].get<float>(), value[2].get<float>());
            return true;
        }
        if (value.is_object())
        {
            if (!value.contains("x") || !value.contains("y") || !value.contains("z"))
                return false;
            out = kVec3(value["x"].get<float>(), value["y"].get<float>(), value["z"].get<float>());
            return true;
        }
        return false;
    }

    std::string nodeTypeName(kNodeType type)
    {
        switch (type)
        {
        case NODE_TYPE_MESH:    return "mesh";
        case NODE_TYPE_CAMERA:  return "camera";
        case NODE_TYPE_LIGHT:   return "light";
        case NODE_TYPE_AUDIO:   return "audio";
        case NODE_TYPE_TERRAIN: return "terrain";
        case NODE_TYPE_DECAL:   return "decal";
        case NODE_TYPE_LIGHT_PROBE_GROUP:      return "light_probe_group";
        case NODE_TYPE_LIGHT_PROBE:            return "light_probe";
        case NODE_TYPE_REFLECTION_PROBE_GROUP: return "reflection_probe_group";
        case NODE_TYPE_REFLECTION_PROBE:       return "reflection_probe";
        case NODE_TYPE_OBJECT:
        default:                return "object";
        }
    }

    std::string logLevelName(LogLevel level)
    {
        switch (level)
        {
        case LogLevel::Warning: return "warning";
        case LogLevel::Error:   return "error";
        case LogLevel::Info:
        default:                return "info";
        }
    }

    std::string playStateName(GamePlayState state)
    {
        switch (state)
        {
        case GamePlayState::Playing: return "Playing";
        case GamePlayState::Paused:  return "Paused";
        case GamePlayState::Stopped:
        default:                     return "Stopped";
        }
    }

    nlohmann::json scriptComponentJson(const kScript &script)
    {
        std::filesystem::path path(script.fileName);
        return {
            {"componentUuid", script.uuid},
            {"scriptUuid", script.scriptUuid},
            {"fileName", script.fileName},
            {"name", path.filename().string()},
            {"isActive", script.isActive}};
    }

    nlohmann::json objectJson(kObject *object)
    {
        nlohmann::json info;
        if (!object)
            return info;

        info["uuid"] = object->getUuid();
        info["name"] = object->getName();
        info["type"] = nodeTypeName(object->getType());
        info["active"] = object->getActive();
        info["isStatic"] = object->getStatic();
        info["tag"] = object->getTag();
        info["tags"] = object->getTags();
        info["layerMask"] = object->getLayerMask();
        info["materialUuid"] = object->getMaterialUuid();
        info["prefabRef"] = object->getPrefabRef();
        info["parentUuid"] = object->getParent() ? object->getParent()->getUuid() : kString();

        nlohmann::json transform;
        transform["position"] = vec3Json(object->getPosition());
        transform["rotationEuler"] = vec3Json(object->getRotationEuler());
        transform["scale"] = vec3Json(object->getScale());
        transform["globalPosition"] = vec3Json(object->getGlobalPosition());
        info["transform"] = transform;

        nlohmann::json children = nlohmann::json::array();
        for (kObject *child : object->getChildren())
            if (child)
                children.push_back(child->getUuid());
        info["children"] = children;

        nlohmann::json scripts = nlohmann::json::array();
        for (const kScript &script : object->getScripts())
            scripts.push_back(scriptComponentJson(script));
        info["scripts"] = scripts;

        nlohmann::json particles = nlohmann::json::array();
        for (const kParticle &particle : object->getParticles())
            particles.push_back(particle.toJson());
        info["particles"] = particles;

        if (kLightProbe *lp = dynamic_cast<kLightProbe *>(object))
        {
            info["influenceRadius"] = lp->getInfluenceRadius();
            info["affectLayerMask"] = lp->getAffectLayerMask();
            info["baked"] = lp->isBaked();
        }
        else if (kReflectionProbe *rp = dynamic_cast<kReflectionProbe *>(object))
        {
            info["influenceRadius"] = rp->getInfluenceRadius();
            info["affectLayerMask"] = rp->getAffectLayerMask();
            info["baked"] = rp->isBaked();
        }

        return info;
    }

    nlohmann::json particleRuntimeJson(kWorld *world)
    {
        nlohmann::json info;
        info["running"] = world != nullptr && world->getParticlesRunning();
        if (world != nullptr)
        {
            if (kParticleManager *pm = world->getParticleManager())
            {
                info["initialized"] = pm->isInitialized();
                info["emitters"] = pm->getEmitterCount();
                info["live"] = pm->getLiveParticleCount();
            }
        }
        return info;
    }

    void forEachObject(kObject *node, const std::function<void(kObject *)> &fn)
    {
        if (!node)
            return;
        for (kObject *child : node->getChildren())
        {
            if (!child)
                continue;
            fn(child);
            forEachObject(child, fn);
        }
    }

    kScriptManager *worldScriptManager(Manager *manager)
    {
        if (!manager)
            return nullptr;
        kWorld *world = manager->getWorld();
        return world ? world->getScriptManager() : nullptr;
    }

    bool resolveScriptPath(Manager *manager, const std::string &input,
                           std::filesystem::path &out, std::string &error)
    {
        namespace fs = std::filesystem;
        if (!manager || manager->projectPath.empty())
        {
            error = "No project is open.";
            return false;
        }
        if (input.empty())
        {
            error = "Missing required argument 'path'.";
            return false;
        }

        std::error_code ec;
        fs::path candidate(input);
        if (candidate.is_absolute())
        {
            if (!fs::exists(candidate, ec))
            {
                error = "Script not found: " + input;
                return false;
            }
            out = fs::weakly_canonical(candidate, ec);
            if (ec)
                out = candidate;
            return true;
        }

        fs::path underAssets = manager->projectPath / "Assets" / candidate;
        if (fs::exists(underAssets, ec))
        {
            out = fs::weakly_canonical(underAssets, ec);
            if (ec)
                out = underAssets;
            return true;
        }

        fs::path underProject = manager->projectPath / candidate;
        if (fs::exists(underProject, ec))
        {
            out = fs::weakly_canonical(underProject, ec);
            if (ec)
                out = underProject;
            return true;
        }

        error = "Script not found under Assets/: " + input;
        return false;
    }

    bool resolveWritableScriptPath(Manager *manager, const std::string &input,
                                   std::filesystem::path &out, std::string &error)
    {
        namespace fs = std::filesystem;
        if (!manager || manager->projectPath.empty())
        {
            error = "No project is open.";
            return false;
        }
        if (input.empty())
        {
            error = "Missing required argument 'path'.";
            return false;
        }

        std::error_code ec;
        fs::path assetsRoot = fs::weakly_canonical(manager->projectPath / "Assets", ec);
        if (ec || !fs::exists(assetsRoot))
        {
            error = "The project's Assets/ folder is not available.";
            return false;
        }

        fs::path candidate(input);
        if (!candidate.is_absolute())
        {
            // "foo.as" and "Assets/foo.as" both mean <project>/Assets/foo.as;
            // strip the redundant leading segment instead of writing to
            // Assets/Assets/.
            std::string relative = candidate.generic_string();
            const std::string assetsPrefix = "assets/";
            if (relative.size() >= assetsPrefix.size() &&
                toLowerCopy(relative.substr(0, assetsPrefix.size())) == assetsPrefix)
            {
                relative = relative.substr(assetsPrefix.size());
                if (relative.empty())
                {
                    error = "Missing file name in 'path'.";
                    return false;
                }
                candidate = fs::path(relative);
            }
        }
        fs::path target = candidate.is_absolute()
                              ? candidate
                              : (manager->projectPath / "Assets" / candidate);
        if (target.extension() != ".as")
            target += ".as";

        fs::create_directories(target.parent_path(), ec);
        if (ec)
        {
            error = "Could not create folder: " + target.parent_path().string();
            return false;
        }

        fs::path canonical = fs::weakly_canonical(target, ec);
        if (ec)
            canonical = target;

        const std::string rootStr = assetsRoot.generic_string();
        const std::string pathStr = canonical.generic_string();
        if (pathStr.rfind(rootStr, 0) != 0)
        {
            error = "Script path must be inside the project's Assets/ folder.";
            return false;
        }

        out = canonical;
        return true;
    }

    // Finds a registered asset UUID from a path suffix ("Ground/TiledRock_Albedo.jpg").
    bool findAssetUuidByPath(Manager *manager, const std::string &path, std::string &uuid)
    {
        if (!manager || path.empty())
            return false;
        std::string needle = toLowerCopy(path);
        std::replace(needle.begin(), needle.end(), '\\', '/');
        for (const auto &entry : manager->fileMap)
        {
            std::string candidate = toLowerCopy(entry.second.path);
            std::replace(candidate.begin(), candidate.end(), '\\', '/');
            if (candidate.size() < needle.size())
                continue;
            if (candidate.compare(candidate.size() - needle.size(), needle.size(), needle) == 0)
            {
                uuid = entry.first;
                return true;
            }
        }
        return false;
    }

    // Resolves an asset reference ("Y Bot.prefab", "Assets/x.prefab" or an
    // absolute path) against the open project.
    bool resolveAssetPath(Manager *manager, const std::string &input,
                          const std::string &extension,
                          std::filesystem::path &out, std::string &error)
    {
        namespace fs = std::filesystem;
        if (!manager || manager->projectPath.empty())
        {
            error = "No project is open.";
            return false;
        }
        if (input.empty())
        {
            error = "Missing required argument 'path'.";
            return false;
        }

        std::error_code ec;
        fs::path candidate(input);
        fs::path resolved;
        if (candidate.is_absolute())
        {
            resolved = candidate;
        }
        else
        {
            fs::path underAssets = manager->projectPath / "Assets" / candidate;
            resolved = fs::exists(underAssets, ec)
                           ? underAssets
                           : (manager->projectPath / candidate);
        }

        if (!fs::exists(resolved, ec))
        {
            error = "Asset not found: " + input;
            return false;
        }
        if (!extension.empty() && resolved.extension() != extension)
        {
            error = "Expected a " + extension + " asset: " + input;
            return false;
        }

        out = resolved;
        return true;
    }

    std::string scriptAssetUuidForPath(Manager *manager,
                                       const std::filesystem::path &absolutePath)
    {
        if (!manager)
            return std::string();
        std::error_code ec;
        const std::string relative =
            std::filesystem::relative(absolutePath, manager->projectPath / "Assets", ec)
                .generic_string();
        if (ec)
            return std::string();
        for (const auto &entry : manager->fileMap)
            if (entry.second.type == "script" && entry.second.path == relative)
                return entry.first;
        return std::string();
    }

    bool logicToGeneratedScript(Manager *manager, const std::filesystem::path &resolved,
                                std::filesystem::path &out)
    {
        if (resolved.extension() != ".logic")
        {
            out = resolved;
            return true;
        }
        try
        {
            std::ifstream in(resolved);
            if (!in.is_open())
                return false;
            nlohmann::json graph;
            in >> graph;
            const std::string uuid = graph.value("uuid", std::string());
            if (uuid.empty() || !manager)
                return false;
            out = manager->projectPath / "Library" / "GeneratedScripts" / (uuid + ".as");
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    nlohmann::json lightingInfoJson(Manager *manager)
    {
        nlohmann::json j;
        if (!manager)
            return j;
        const LightingBakeSettings &s = manager->lightingSettings;
        j["opened"] = manager->projectOpened;
        j["status"] = manager->lightingStatus;
        j["lastBake"] = manager->lightingLastBake;
        j["cacheBytes"] = manager->lightingCacheBytes;
        j["cacheLocation"] = "Library/Lighting";
        j["settings"] = {
            {"lightmapResolution", s.lightmapResolution},
            {"lightmapSamples", s.lightmapSamples},
            {"lightBounces", s.lightBounces},
            {"lightmapDenoiser", s.lightmapDenoiser},
            {"bakeDevice", s.bakeDevice},
            {"bakeLightmaps", s.bakeLightmaps},
            {"bakeLightProbes", s.bakeLightProbes},
            {"bakeReflectionProbes", s.bakeReflectionProbes},
            {"lightProbeSpacing", s.lightProbeSpacing},
            {"lightProbeSamples", s.lightProbeSamples},
            {"reflectionProbeSpacing", s.reflectionProbeSpacing},
            {"reflectionProbeResolution", s.reflectionProbeResolution}};
        j["counts"] = {
            {"lightmaps", manager->lightingLightmapCount},
            {"lightProbes", manager->lightingLightProbeCount},
            {"reflectionProbes", manager->lightingReflectionProbeCount}};

        nlohmann::json lightmaps = nlohmann::json::array();
        for (const LightingLightmapCacheEntry &e : manager->lightingLightmapCache)
        {
            lightmaps.push_back({
                {"key", e.key}, {"file", e.file},
                {"meshUuid", e.meshUuid}, {"meshName", e.meshName},
                {"width", e.width}, {"height", e.height}, {"scale", e.scale},
                {"usePrimaryUV", e.usePrimaryUV}});
        }
        j["lightmaps"] = lightmaps;

        nlohmann::json lightProbes = nlohmann::json::array();
        for (const LightingLightProbeCacheEntry &e : manager->lightingLightProbeCache)
            lightProbes.push_back({{"uuid", e.uuid}, {"name", e.name},
                                   {"irradiance", vec3Json(e.irradiance)}});
        j["lightProbes"] = lightProbes;

        nlohmann::json reflectionProbes = nlohmann::json::array();
        for (const LightingReflectionProbeCacheEntry &e : manager->lightingReflectionProbeCache)
            reflectionProbes.push_back({{"uuid", e.uuid}, {"name", e.name},
                                        {"fileBase", e.fileBase},
                                        {"resolution", e.resolution}});
        j["reflectionProbes"] = reflectionProbes;

        if (kLightProbeGroup *group = manager->getSelectedLightProbeGroup())
        {
            int count = 0;
            for (kObject *child : group->getChildren())
                if (dynamic_cast<kLightProbe *>(child))
                    ++count;
            j["selectedGroup"] = {{"uuid", group->getUuid()},
                                  {"name", group->getName()},
                                  {"type", "light_probe_group"},
                                  {"probeSize", group->getProbeSize()},
                                  {"probesVisible", group->getProbesVisible()},
                                  {"probeCount", count}};
        }
        else if (kReflectionProbeGroup *group = manager->getSelectedReflectionProbeGroup())
        {
            int count = 0;
            for (kObject *child : group->getChildren())
                if (dynamic_cast<kReflectionProbe *>(child))
                    ++count;
            j["selectedGroup"] = {{"uuid", group->getUuid()},
                                  {"name", group->getName()},
                                  {"type", "reflection_probe_group"},
                                  {"probeSize", group->getProbeSize()},
                                  {"probesVisible", group->getProbesVisible()},
                                  {"staticMeshOnly", group->getStaticMeshOnly()},
                                  {"probeCount", count}};
        }
        return j;
    }
}

PanelMcp::PanelMcp(kGuiManager *setGuiManager, Manager *setManager)
    : manager(setManager), gui(setGuiManager)
{
    loadConfig();
}

PanelMcp::~PanelMcp()
{
    server.stop();
}

std::string PanelMcp::configPath() const
{
    if (manager && manager->projectOpened && !manager->projectPath.empty())
        return (manager->projectPath / "Config" / "mcp.json").string();
    return "mcp_config.json";
}

void PanelMcp::loadConfig()
{
    const std::string path = configPath();
    std::ifstream stream(path);
    if (!stream.is_open())
        return; // No saved settings yet; keep defaults.

    const std::string content((std::istreambuf_iterator<char>(stream)),
                              std::istreambuf_iterator<char>());
    nlohmann::json settings = nlohmann::json::parse(content, nullptr, false);
    if (settings.is_discarded() || !settings.is_object())
    {
        configMessage = "Could not parse " + path;
        configMessageIsError = true;
        return;
    }

    host = settings.value("host", host);
    port = settings.value("port", port);
    endpoint = settings.value("endpoint", endpoint);
    serverName = settings.value("serverName", serverName);
    serverVersion = settings.value("serverVersion", serverVersion);
    authEnabled = settings.value("authEnabled", authEnabled);
    authToken = settings.value("authToken", authToken);

    if (port < 1 || port > 65535)
        port = 8765;
    endpoint = normalizeEndpoint(endpoint);

    configMessage = "Loaded settings from " + path;
    configMessageIsError = false;
}

void PanelMcp::saveConfig()
{
    const std::string path = configPath();
    const std::filesystem::path filePath(path);
    std::error_code ec;
    if (filePath.has_parent_path())
        std::filesystem::create_directories(filePath.parent_path(), ec);
    if (ec)
    {
        configMessage = "Could not create " + filePath.parent_path().string();
        configMessageIsError = true;
        return;
    }

    std::ofstream stream(path, std::ios::trunc);
    if (!stream.is_open())
    {
        configMessage = "Could not write " + path;
        configMessageIsError = true;
        return;
    }

    nlohmann::json settings = {
        {"host", host},
        {"port", port},
        {"endpoint", normalizeEndpoint(endpoint)},
        {"serverName", serverName},
        {"serverVersion", serverVersion},
        {"authEnabled", authEnabled},
        {"authToken", authToken}};

    stream << settings.dump(2) << std::endl;
    configMessage = "Saved settings to " + path;
    configMessageIsError = false;
}

McpServerConfig PanelMcp::currentConfig() const
{
    McpServerConfig config;
    config.host = host;
    config.port = port;
    config.endpoint = normalizeEndpoint(endpoint);
    config.serverName = serverName;
    config.serverVersion = serverVersion;
    config.authEnabled = authEnabled && !authToken.empty();
    config.authToken = authToken;
    return config;
}

nlohmann::json PanelMcp::buildSnapshot() const
{
    nlohmann::json snapshot;
    snapshot["server"] = {
        {"name", serverName},
        {"version", serverVersion},
        {"state", server.getStateString()},
        {"running", server.isRunning()},
        {"url", previewUrl(host, port, endpoint)},
        {"port", port},
        {"endpoint", normalizeEndpoint(endpoint)},
        {"authEnabled", authEnabled && !authToken.empty()},
        {"requestCount", server.getRequestCount()}};

    snapshot["panels"] = {
        {"world", showPanel.world},
        {"inspector", showPanel.inspector},
        {"hierarchy", showPanel.hierarchy},
        {"project", showPanel.project},
        {"console", showPanel.console},
        {"shaderEditor", showPanel.shaderEditor},
        {"scriptEditor", showPanel.scriptEditor},
        {"game", showPanel.game},
        {"animatorEditor", showPanel.animatorEditor},
        {"animationEditor", showPanel.animationEditor},
        {"particleEditor", showPanel.particleEditor},
        {"guiEditor", showPanel.guiEditor},
        {"mcp", showPanel.mcp},
        {"lighting", showPanel.lighting}};

    nlohmann::json editor = {
        {"projectOpened", manager ? manager->projectOpened : false},
        {"projectName", manager ? manager->projectName : std::string()},
        {"projectPath", (manager && !manager->projectPath.empty())
                            ? manager->projectPath.string()
                            : std::string()},
        {"sceneObjectCount", 0},
        {"selectedObjects", nlohmann::json::array()}};

    if (manager)
    {
        if (kScene *scene = manager->getScene())
        {
            // Count what list_scene_objects reports: objects loaded from a world
            // hang off the root node and are not all present in getObjects().
            std::size_t objectCount = 0;
            forEachObject(scene->getRootNode(), [&](kObject *object)
            {
                if (object)
                    ++objectCount;
            });
            editor["sceneObjectCount"] = objectCount;
        }
        for (const auto &uuid : manager->selectedObjects)
            editor["selectedObjects"].push_back(uuid);
    }

    snapshot["editor"] = editor;
    return snapshot;
}

void PanelMcp::update()
{
    // Drain tool calls that need to run on the main thread first, then publish
    // the status snapshot, so a client reading status right after a mutation
    // sees the new state rather than the previous frame's.
    McpCommand command;
    while (server.pollCommand(command))
    {
        nlohmann::json result = nlohmann::json::object();
        std::string error;
        const bool ok = executeCommand(command, result, error);
        server.completeCommand(command.id, ok, result, error);
    }

    // Keep the read-only tool snapshot in sync with the editor. The snapshot is
    // only consumed by network requests, so skip the per-frame allocation while
    // the server is stopped.
    if (server.isRunning())
        server.setStatusSnapshot(buildSnapshot());

    // Log lifecycle changes to the editor console so users notice clients
    // connecting or a failed start without watching the panel.
    const McpServerState state = server.getState();
    if (state != lastServerState)
    {
        if (state == McpServerState::Running && manager && manager->panelConsole)
            manager->panelConsole->addLog(LogLevel::Info, "[MCP] Server listening on %s",
                                          previewUrl(host, port, endpoint).c_str());
        else if (state == McpServerState::Error && manager && manager->panelConsole)
            manager->panelConsole->addLog(LogLevel::Error, "[MCP] %s",
                                          server.getLastError().c_str());
        else if (state == McpServerState::Stopped && manager && manager->panelConsole)
            manager->panelConsole->addLog(LogLevel::Info, "[MCP] Server stopped");
        lastServerState = state;
    }

    // When a project is opened or closed the settings file location changes;
    // reload it if the project provides its own Config/mcp.json.
    const bool projectOpened = manager && manager->projectOpened;
    if (!projectStateKnown || projectOpened != lastProjectOpened)
    {
        projectStateKnown = true;
        lastProjectOpened = projectOpened;
        std::ifstream probe(configPath());
        if (probe.is_open())
        {
            probe.close();
            if (server.isRunning())
                server.stop();
            loadConfig();
        }

    }


    // Opt-in automation hook used by the editor's MCP test harness:
    // KEMENA_MCP_AUTOSTART=1 starts the listener once a project is reachable, so
    // tests can drive the editor without clicking. It runs after the
    // project-open reload above so the project's Config/mcp.json wins.
    if (!autoStartChecked)
    {
        autoStartChecked = true;
#ifdef _WIN32
        char *autoStartValue = nullptr;
        size_t autoStartLength = 0;
        _dupenv_s(&autoStartValue, &autoStartLength, "KEMENA_MCP_AUTOSTART");
        const std::string autoStart = autoStartValue != nullptr ? autoStartValue : "";
        std::free(autoStartValue);
#else
        const char *autoStartValue = std::getenv("KEMENA_MCP_AUTOSTART");
        const std::string autoStart = autoStartValue != nullptr ? autoStartValue : "";
#endif
        if (!autoStart.empty() && autoStart != "0" && !server.isRunning())
        {
            saveConfig();
            server.start(currentConfig());
            server.setStatusSnapshot(buildSnapshot());
        }
    }
}

bool PanelMcp::applyPanelVisibility(const std::string &panel, bool visible,
                                    std::string &error)
{
    const std::string key = toLowerCopy(panel);
    const char *focusWindow = nullptr;

    if (key == "world")
    {
        showPanel.world = visible;
        focusWindow = "World";
    }
    else if (key == "inspector")
    {
        showPanel.inspector = visible;
        focusWindow = "Inspector";
    }
    else if (key == "hierarchy")
    {
        showPanel.hierarchy = visible;
        focusWindow = "Hierarchy";
    }
    else if (key == "project")
    {
        showPanel.project = visible;
        focusWindow = "Project";
    }
    else if (key == "console")
    {
        showPanel.console = visible;
        focusWindow = "Console";
    }
    else if (key == "shadereditor")
    {
        showPanel.shaderEditor = visible;
        focusWindow = "Shader";
    }
    else if (key == "scripteditor")
    {
        showPanel.scriptEditor = visible;
        focusWindow = "Logic Graph";
    }
    else if (key == "game")
    {
        showPanel.game = visible;
        focusWindow = "Game";
    }
    else if (key == "animatoreditor")
    {
        showPanel.animatorEditor = visible;
        focusWindow = "AnimatorEditor";
    }
    else if (key == "animationeditor")
    {
        showPanel.animationEditor = visible;
        focusWindow = "CinematicEditor";
    }
    else if (key == "particleeditor")
    {
        showPanel.particleEditor = visible;
        focusWindow = "Particle Editor";
    }
    else if (key == "guieditor")
    {
        showPanel.guiEditor = visible;
        focusWindow = "IngameUI";
    }
    else if (key == "mcp")
    {
        showPanel.mcp = visible;
        focusWindow = "MCP Server";
    }
    else if (key == "lighting")
    {
        showPanel.lighting = visible;
        focusWindow = "Lighting";
    }
    else
    {
        error = "Unknown panel '" + panel +
                "'. Expected one of: world, inspector, hierarchy, project, "
                "console, shaderEditor, scriptEditor, game, animatorEditor, "
                "animationEditor, particleEditor, guiEditor, mcp, lighting.";
        return false;
    }

    if (visible && focusWindow)
        pendingFocusWindow = focusWindow;
    return true;
}

static const char *cinematicPropertyName(AnimTrackProperty p)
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
        case AnimTrackProperty::ObjectProperty: return "Property";
    }
    return "Position";
}

/** @brief Serialized property name of a track (custom path for ObjectProperty). */
static std::string cinematicTrackPropertyName(const AnimTrack &t)
{
    if (t.property == AnimTrackProperty::ObjectProperty && !t.propertyPath.empty())
        return t.propertyPath;
    return cinematicPropertyName(t.property);
}

static bool cinematicPropertyFromName(const std::string &name, AnimTrackProperty &out)
{
    const std::string n = toLowerCopy(name);
    if (n == "position" || n == "pos") { out = AnimTrackProperty::Position; return true; }
    if (n == "rotation" || n == "rot") { out = AnimTrackProperty::Rotation; return true; }
    if (n == "scale" || n == "scl")    { out = AnimTrackProperty::Scale; return true; }
    if (n == "lookat" || n == "look_at" || n == "la") { out = AnimTrackProperty::LookAt; return true; }
    if (n == "uix" || n == "ui_x" || n == "ui x") { out = AnimTrackProperty::UiX; return true; }
    if (n == "uiy" || n == "ui_y" || n == "ui y") { out = AnimTrackProperty::UiY; return true; }
    if (n == "uiscale" || n == "ui_scale" || n == "ui scale") { out = AnimTrackProperty::UiScale; return true; }
    if (n == "uirotation" || n == "ui_rotation" || n == "ui rotation") { out = AnimTrackProperty::UiRotation; return true; }
    if (n == "uiopacity" || n == "ui_opacity" || n == "ui opacity") { out = AnimTrackProperty::UiOpacity; return true; }
    if (n == "uiframe" || n == "ui_frame" || n == "ui frame") { out = AnimTrackProperty::UiFrame; return true; }
    return false;
}

static const char *cinematicEasingName(AnimEasing e)
{
    switch (e)
    {
        case AnimEasing::Linear:     return "Linear";
        case AnimEasing::Step:       return "Step";
        case AnimEasing::EaseIn:     return "Ease In";
        case AnimEasing::EaseOut:    return "Ease Out";
        case AnimEasing::EaseInOut:  return "Ease In/Out";
        case AnimEasing::CubicIn:    return "Cubic In";
        case AnimEasing::CubicOut:   return "Cubic Out";
        case AnimEasing::CubicInOut: return "Cubic In/Out";
        case AnimEasing::SineIn:     return "Sine In";
        case AnimEasing::SineOut:    return "Sine Out";
        case AnimEasing::SineInOut:  return "Sine In/Out";
    }
    return "Linear";
}

static AnimEasing cinematicEasingFromName(const std::string &name)
{
    const std::string n = toLowerCopy(name);
    if (n == "step") return AnimEasing::Step;
    if (n == "ease in" || n == "easein") return AnimEasing::EaseIn;
    if (n == "ease out" || n == "easeout") return AnimEasing::EaseOut;
    if (n == "ease in/out" || n == "easeinout" || n == "ease in out") return AnimEasing::EaseInOut;
    if (n == "cubic in" || n == "cubicin") return AnimEasing::CubicIn;
    if (n == "cubic out" || n == "cubicout") return AnimEasing::CubicOut;
    if (n == "cubic in/out" || n == "cubicinout" || n == "cubic in out") return AnimEasing::CubicInOut;
    if (n == "sine in" || n == "sinein") return AnimEasing::SineIn;
    if (n == "sine out" || n == "sineout") return AnimEasing::SineOut;
    if (n == "sine in/out" || n == "sineinout" || n == "sine in out") return AnimEasing::SineInOut;
    return AnimEasing::Linear;
}

static nlohmann::json cinematicRuntimeJson()
{
    kCinematicStatus s;
    getCinematicStatus(s);
    nlohmann::json j;
    j["loaded"] = s.loaded;
    j["active"] = s.active;
    j["paused"] = s.paused;
    j["endReached"] = s.endReached;
    j["phase"] = s.phase;
    j["time"] = s.time;
    j["duration"] = s.duration;
    j["speed"] = s.speed;
    j["endMode"] = (s.endMode == 1) ? "return" : "pause";
    j["transitionType"] = s.transitionType;
    j["transitionDuration"] = s.transitionDuration;
    j["cameraActive"] = s.cameraActive;
    j["cameraUuid"] = s.cameraUuid;
    j["fadeAlpha"] = s.fadeAlpha;
    j["fadeColor"] = nlohmann::json::array({s.fadeColor.x, s.fadeColor.y, s.fadeColor.z});

    // Sampled UI widget values (empty when no cinematic is active).
    std::vector<kCinematicUiValue> uiVals;
    getCinematicUiOverrides(uiVals);
    nlohmann::json uiArr = nlohmann::json::array();
    for (const auto &v : uiVals)
    {
        uiArr.push_back({
            {"objectUuid", v.objectUuid},
            {"widgetId", v.widgetId},
            {"channel", v.channel},
            {"value", v.value}
        });
    }
    j["uiOverrides"] = uiArr;
    return j;
}

static nlohmann::json cinematicDocJson(const AnimationDoc &doc)
{
    nlohmann::json j;
    j["name"] = doc.name;
    j["type"] = doc.type;
    j["duration"] = doc.duration;
    j["fps"] = doc.fps;
    j["camera"] = { {"uuid", doc.cameraUuid}, {"name", doc.cameraName} };
    j["transition"] = { {"type", doc.transitionType}, {"duration", doc.transitionDuration},
                        {"easing", doc.transitionEasing},
                        {"fadeColor", nlohmann::json::array({doc.transitionFadeColor.x,
                                                              doc.transitionFadeColor.y,
                                                              doc.transitionFadeColor.z})} };
    j["end"] = { {"mode", doc.endMode}, {"fade", doc.endFade},
                 {"fadeColor", nlohmann::json::array({doc.endFadeColor.x,
                                                      doc.endFadeColor.y,
                                                      doc.endFadeColor.z})} };

    nlohmann::json tracks = nlohmann::json::array();
    for (const auto &t : doc.tracks)
    {
        nlohmann::json tj;
        tj["objectUuid"] = t.objectUuid;
        tj["objectName"] = t.objectName;
        tj["property"] = cinematicTrackPropertyName(t);
        if (animTrackPropertyIsUi(t.property))
        {
            tj["widgetId"] = t.widgetId;
            tj["widgetName"] = t.widgetName;
        }
        nlohmann::json kfs = nlohmann::json::array();
        for (const auto &k : t.keyframes)
        {
            nlohmann::json kj;
            kj["time"] = k.time;
            kj["value"] = nlohmann::json::array({k.value.x, k.value.y, k.value.z});
            kj["easing"] = cinematicEasingName(k.easing);
            kfs.push_back(kj);
        }
        tj["keyframes"] = kfs;
        tracks.push_back(tj);
    }
    j["tracks"] = tracks;

    nlohmann::json events = nlohmann::json::array();
    for (const auto &e : doc.events)
    {
        nlohmann::json ej;
        ej["time"] = e.time;
        ej["functionName"] = e.functionName;
        ej["params"] = e.params;
        ej["objectUuid"] = e.objectUuid;
        ej["objectName"] = e.objectName;
        events.push_back(ej);
    }
    j["events"] = events;

    nlohmann::json audio = nlohmann::json::array();
    for (const auto &a : doc.audioCues)
    {
        nlohmann::json aj;
        aj["time"] = a.time;
        aj["audioUuid"] = a.audioUuid;
        aj["audioName"] = a.audioName;
        aj["audioFile"] = a.audioFile;
        aj["volume"] = a.volume;
        aj["loop"] = a.loop;
        aj["fadeIn"] = a.fadeIn;
        aj["fadeOut"] = a.fadeOut;
        aj["crossFadeTargetUuid"] = a.crossFadeTargetUuid;
        aj["crossFadeTargetFile"] = a.crossFadeTargetFile;
        aj["crossFadeDuration"] = a.crossFadeDuration;
        audio.push_back(aj);
    }
    j["audio"] = audio;
    j["dirty"] = doc.dirty;
    return j;
}

static int particleShapeIndex(const std::string &name)
{
    const std::string n = toLowerCopy(name);
    if (n == "sphere") return 1;
    if (n == "cone") return 2;
    if (n == "box") return 3;
    if (n == "hemisphere") return 4;
    if (n == "circle" || n == "disc") return 5;
    if (n == "ring") return 6;
    if (n == "line") return 7;
    if (n == "cylinder") return 8;
    return 0;
}

static int particleAffectorIndex(const std::string &name)
{
    const std::string n = toLowerCopy(name);
    if (n == "drag") return 1;
    if (n == "wind") return 2;
    if (n == "vortex") return 3;
    if (n == "attractor") return 4;
    if (n == "repulsor") return 5;
    if (n == "turbulence") return 6;
    return 0;
}

static int particleRenderModeIndex(const std::string &name)
{
    const std::string n = toLowerCopy(name);
    if (n == "mesh") return 1;
    if (n == "trail") return 2;
    return 0;
}

static int particleBlendModeIndex(const std::string &name)
{
    return (toLowerCopy(name) == "additive") ? 1 : 0;
}

static void particleVec3ArrayToObject(nlohmann::json &v)
{
    if (v.is_array() && v.size() >= 3)
        v = {{"x", v[0]}, {"y", v[1]}, {"z", v[2]}};
}

static void normalizeParticleFields(nlohmann::json &f)
{
    if (!f.is_object())
        return;
    if (f.contains("shape") && f["shape"].is_string())
        f["shape"] = particleShapeIndex(f["shape"].get<std::string>());
    if (f.contains("render_mode") && f["render_mode"].is_string())
        f["render_mode"] = particleRenderModeIndex(f["render_mode"].get<std::string>());
    if (f.contains("blend_mode") && f["blend_mode"].is_string())
        f["blend_mode"] = particleBlendModeIndex(f["blend_mode"].get<std::string>());
    for (const char *key : {"start_velocity", "velocity_variance", "shape_size"})
        if (f.contains(key))
            particleVec3ArrayToObject(f[key]);
    for (const char *key : {"color_start", "color_end"})
    {
        if (f.contains(key) && f[key].is_array() && f[key].size() >= 4)
        {
            const auto a = f[key];
            f[key] = {{"r", a[0]}, {"g", a[1]}, {"b", a[2]}, {"a", a[3]}};
        }
    }
    if (f.contains("affectors") && f["affectors"].is_array())
    {
        for (auto &a : f["affectors"])
        {
            if (!a.is_object())
                continue;
            if (a.contains("type") && a["type"].is_string())
                a["type"] = particleAffectorIndex(a["type"].get<std::string>());
            if (a.contains("vector"))
                particleVec3ArrayToObject(a["vector"]);
        }
    }
    // Curves: accept friendly {time,value} / {time,color:[r,g,b,a]} forms too.
    for (const char *key : {"size_curve", "speed_curve"})
    {
        if (f.contains(key) && f[key].is_array())
        {
            for (auto &k : f[key])
            {
                if (!k.is_object()) continue;
                if (!k.contains("t") && k.contains("time")) k["t"] = k["time"];
                if (!k.contains("v") && k.contains("value")) k["v"] = k["value"];
            }
        }
    }
    if (f.contains("color_curve") && f["color_curve"].is_array())
    {
        for (auto &k : f["color_curve"])
        {
            if (!k.is_object()) continue;
            if (!k.contains("t") && k.contains("time")) k["t"] = k["time"];
            if (k.contains("color") && k["color"].is_array() && k["color"].size() >= 4)
            {
                const auto c = k["color"];
                k["r"] = c[0]; k["g"] = c[1]; k["b"] = c[2]; k["a"] = c[3];
            }
        }
    }
}

static bool applyParticleEmitterFields(ParticleEmitterDef &emitter,
                                       const nlohmann::json &fields,
                                       std::string &error)
{
    if (!fields.is_object())
    {
        error = "'fields' must be an object.";
        return false;
    }
    nlohmann::json merged = emitter.toJson();
    for (auto it = fields.begin(); it != fields.end(); ++it)
        merged[it.key()] = it.value();
    normalizeParticleFields(merged);
    ParticleEmitterDef updated = emitter;
    updated.fromJson(merged);
    emitter = updated;
    return true;
}

static nlohmann::json particleDocSummary(PanelParticle *panel, Manager *manager)
{
    nlohmann::json j;
    j["filePath"] = panel->getFilePath();
    j["dirty"] = panel->isDirty();
    j["revision"] = panel->getRevision();
    j["document"] = panel->getDocument().toJson();
    const bool previewMode = manager && manager->particlePreviewActive;
    j["previewMode"] = previewMode;
    j["previewPlaying"] = panel->isPreviewPlaying();
    j["previewTime"] = panel->getPreviewTime();
    int live = 0;
    if (previewMode && manager->previewWorld)
    {
        if (kParticleManager *pm = manager->previewWorld->getParticleManager())
            live = pm->getLiveParticleCount();
    }
    j["liveParticles"] = live;
    if (manager)
        j["mainWorldParticles"] = particleRuntimeJson(manager->getWorld());
    return j;
}

bool PanelMcp::executeCommand(const McpCommand &command, nlohmann::json &result,
                              std::string &error)
{
    namespace fs = std::filesystem;

    // --- Editor panel visibility -------------------------------------------
    if (command.tool == "kemena_set_panel_visibility")
    {
        const std::string panel = command.arguments.value("panel", "");
        const bool visible = command.arguments.value("visible", true);
        if (panel.empty())
        {
            error = "Missing required argument 'panel'.";
            return false;
        }
        if (!applyPanelVisibility(panel, visible, error))
            return false;
        result = {{"panel", panel}, {"visible", visible}};
        return true;
    }

    // --- Console write ------------------------------------------------------
    if (command.tool == "kemena_console_log")
    {
        const std::string message = command.arguments.value("message", "");
        if (message.empty())
        {
            error = "Missing required argument 'message'.";
            return false;
        }
        if (!manager || !manager->panelConsole)
        {
            error = "The Console panel is not available.";
            return false;
        }

        const std::string level = toLowerCopy(command.arguments.value("level", "info"));
        LogLevel logLevel = LogLevel::Info;
        if (level == "warning")
            logLevel = LogLevel::Warning;
        else if (level == "error")
            logLevel = LogLevel::Error;

        manager->panelConsole->addLog(logLevel, "[MCP] %s", message.c_str());
        result = {{"logged", true}, {"level", level}};
        return true;
    }

    // --- Scene object listing ----------------------------------------------
    if (command.tool == "kemena_list_scene_objects")
    {
        nlohmann::json objects = nlohmann::json::array();
        if (manager)
        {
            if (kScene *scene = manager->getScene())
            {
                forEachObject(scene->getRootNode(), [&](kObject *object)
                {
                    if (!object)
                        return;
                    objects.push_back({
                        {"uuid", object->getUuid()},
                        {"name", object->getName()},
                        {"type", nodeTypeName(object->getType())},
                        {"active", object->getActive()},
                        {"parentUuid", object->getParent() ? object->getParent()->getUuid()
                                                           : kString()}});
                });
            }
        }

        result = {{"scene", manager ? "active" : "unavailable"},
                  {"count", objects.size()},
                  {"objects", objects}};
        return true;
    }

    // --- Selection ----------------------------------------------------------
    if (command.tool == "kemena_select_object")
    {
        const std::string uuid = command.arguments.value("uuid", "");
        if (uuid.empty())
        {
            error = "Missing required argument 'uuid'.";
            return false;
        }
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }

        const bool clearSelection = command.arguments.value("clearSelection", true);
        manager->selectObject(uuid, clearSelection);
        result = {{"uuid", uuid}, {"clearSelection", clearSelection}};
        return true;
    }

    // =======================================================================
    // AngelScript introspection
    // =======================================================================
    if (command.tool == "kemena_script_api")
    {
        kScriptManager *sm = worldScriptManager(manager);
        if (!sm || !sm->getEngine())
        {
            error = "No AngelScript engine is available (open a project first).";
            return false;
        }

        asIScriptEngine *engine = sm->getEngine();
        const std::string filter = toLowerCopy(command.arguments.value("typeFilter", ""));
        const bool includeMethods = command.arguments.value("includeMethods", true);

        nlohmann::json types = nlohmann::json::array();
        const asUINT typeCount = engine->GetObjectTypeCount();
        for (asUINT i = 0; i < typeCount; ++i)
        {
            asITypeInfo *typeInfo = engine->GetObjectTypeByIndex(i);
            if (!typeInfo)
                continue;
            const std::string name = typeInfo->GetName() ? typeInfo->GetName() : "";
            if (!filter.empty() && toLowerCopy(name).find(filter) == std::string::npos)
                continue;

            nlohmann::json typeJson;
            typeJson["name"] = name;
            const char *ns = typeInfo->GetNamespace();
            if (ns && *ns)
                typeJson["namespace"] = ns;

            if (includeMethods)
            {
                nlohmann::json methods = nlohmann::json::array();
                const asUINT methodCount = typeInfo->GetMethodCount();
                for (asUINT m = 0; m < methodCount; ++m)
                {
                    asIScriptFunction *fn = typeInfo->GetMethodByIndex(m);
                    if (fn && fn->GetDeclaration(false))
                        methods.push_back(fn->GetDeclaration(false));
                }
                typeJson["methods"] = methods;

                nlohmann::json properties = nlohmann::json::array();
                const asUINT propertyCount = typeInfo->GetPropertyCount();
                for (asUINT p = 0; p < propertyCount; ++p)
                {
                    const char *propName = nullptr;
                    int typeId = 0;
                    typeInfo->GetProperty(p, &propName, &typeId);
                    if (propName)
                        properties.push_back(propName);
                }
                if (!properties.empty())
                    typeJson["properties"] = properties;
            }
            types.push_back(typeJson);
        }

        nlohmann::json globalFunctions = nlohmann::json::array();
        const asUINT globalFnCount = engine->GetGlobalFunctionCount();
        for (asUINT i = 0; i < globalFnCount; ++i)
        {
            asIScriptFunction *fn = engine->GetGlobalFunctionByIndex(i);
            if (fn && fn->GetDeclaration(false))
                globalFunctions.push_back(fn->GetDeclaration(false));
        }

        nlohmann::json globalProperties = nlohmann::json::array();
        const asUINT globalPropCount = engine->GetGlobalPropertyCount();
        for (asUINT i = 0; i < globalPropCount; ++i)
        {
            const char *propName = nullptr;
            engine->GetGlobalPropertyByIndex(i, &propName);
            if (propName)
                globalProperties.push_back(propName);
        }

        nlohmann::json enums = nlohmann::json::array();
        const asUINT enumCount = engine->GetEnumCount();
        for (asUINT i = 0; i < enumCount; ++i)
        {
            asITypeInfo *enumType = engine->GetEnumByIndex(i);
            if (!enumType)
                continue;
            nlohmann::json enumJson;
            enumJson["name"] = enumType->GetName() ? enumType->GetName() : "";
            nlohmann::json values = nlohmann::json::array();
            const asUINT valueCount = enumType->GetEnumValueCount();
            for (asUINT v = 0; v < valueCount; ++v)
            {
                int numericValue = 0;
                const char *valueName = enumType->GetEnumValueByIndex(v, &numericValue);
                if (valueName)
                    values.push_back({{"name", valueName}, {"value", numericValue}});
            }
            enumJson["values"] = values;
            enums.push_back(enumJson);
        }

        nlohmann::json lifecycleEvents = nlohmann::json::array();
        for (int e = 0; e < static_cast<int>(K_SCRIPT_EVENT_COUNT); ++e)
            lifecycleEvents.push_back({{"index", e},
                                       {"declaration", kScriptEventDecl(static_cast<kScriptEvent>(e))}});

        result = {
            {"types", types},
            {"globalFunctions", globalFunctions},
            {"globalProperties", globalProperties},
            {"enums", enums},
            {"lifecycleEvents", lifecycleEvents},
            {"typeCount", typeCount},
            {"globalFunctionCount", globalFnCount}};
        return true;
    }

    // =======================================================================
    // Script asset management
    // =======================================================================
    if (command.tool == "kemena_list_scripts")
    {
        if (!manager || manager->projectPath.empty())
        {
            error = "No project is open.";
            return false;
        }

        // Map of absolute script path -> objects that attach it.
        std::unordered_map<std::string, std::vector<std::string>> attachments;
        if (kScene *scene = manager->getScene())
        {
            forEachObject(scene->getRootNode(), [&](kObject *object)
            {
                for (const kScript &script : object->getScripts())
                {
                    if (script.fileName.empty())
                        continue;
                    std::error_code ec;
                    fs::path absolute = fs::weakly_canonical(fs::path(script.fileName), ec);
                    if (ec)
                        absolute = fs::path(script.fileName);
                    attachments[absolute.generic_string()].push_back(object->getUuid());
                }
            });
        }

        auto attachedFor = [&](const fs::path &path) -> nlohmann::json
        {
            nlohmann::json list = nlohmann::json::array();
            std::error_code ec;
            fs::path absolute = fs::weakly_canonical(path, ec);
            if (ec)
                absolute = path;
            auto it = attachments.find(absolute.generic_string());
            if (it != attachments.end())
                for (const auto &uuid : it->second)
                    list.push_back(uuid);
            return list;
        };

        std::vector<nlohmann::json> entries;
        fs::path assetsDir = manager->projectPath / "Assets";
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(assetsDir, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec)
                break;
            if (!it->is_regular_file())
                continue;
            const fs::path &path = it->path();
            const std::string extension = path.extension().string();
            if (extension != ".as" && extension != ".logic")
                continue;

            nlohmann::json entry;
            entry["path"] = fs::relative(path, assetsDir, ec).generic_string();
            entry["absolutePath"] = path.generic_string();

            if (extension == ".as")
            {
                entry["kind"] = "text";
                entry["assetUuid"] = scriptAssetUuidForPath(manager, path);
                entry["attachedTo"] = attachedFor(path);
            }
            else
            {
                std::string uuid;
                try
                {
                    std::ifstream in(path);
                    if (in.is_open())
                    {
                        nlohmann::json graph;
                        in >> graph;
                        uuid = graph.value("uuid", std::string());
                    }
                }
                catch (...)
                {
                }
                entry["kind"] = "logic";
                entry["assetUuid"] = uuid;
                fs::path generated = manager->projectPath / "Library" / "GeneratedScripts" / (uuid + ".as");
                entry["generatedPath"] = generated.generic_string();
                entry["attachedTo"] = attachedFor(generated);
            }
            entries.push_back(entry);
        }

        std::sort(entries.begin(), entries.end(),
                  [](const nlohmann::json &a, const nlohmann::json &b)
                  { return a.value("path", std::string()) < b.value("path", std::string()); });

        nlohmann::json scripts = nlohmann::json::array();
        for (const auto &entry : entries)
            scripts.push_back(entry);

        result = {{"count", scripts.size()}, {"scripts", scripts}};
        return true;
    }

    if (command.tool == "kemena_read_script")
    {
        fs::path scriptPath;
        if (!resolveScriptPath(manager, command.arguments.value("path", ""), scriptPath, error))
            return false;

        std::ifstream in(scriptPath, std::ios::binary);
        if (!in.is_open())
        {
            error = "Could not open script: " + scriptPath.string();
            return false;
        }
        const std::string source((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());

        std::error_code ec;
        std::string relative =
            fs::relative(scriptPath, manager->projectPath / "Assets", ec).generic_string();
        if (ec)
            relative = scriptPath.filename().string();

        result = {{"path", scriptPath.generic_string()},
                  {"relativePath", relative},
                  {"size", source.size()},
                  {"source", source}};
        return true;
    }

    if (command.tool == "kemena_write_script")
    {
        fs::path scriptPath;
        if (!resolveWritableScriptPath(manager, command.arguments.value("path", ""), scriptPath, error))
            return false;

        if (!command.arguments.contains("source"))
        {
            error = "Missing required argument 'source'.";
            return false;
        }
        const std::string source = command.arguments.value("source", std::string());
        const bool overwrite = command.arguments.value("overwrite", true);
        std::error_code ec;
        if (!overwrite && fs::exists(scriptPath, ec))
        {
            error = "Script already exists and overwrite is false: " + scriptPath.string();
            return false;
        }

        std::ofstream out(scriptPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
        {
            error = "Could not write script: " + scriptPath.string();
            return false;
        }
        out << source;
        out.close();

        manager->checkAssetChange();
        manager->projectSaved = false;

        std::string relative =
            fs::relative(scriptPath, manager->projectPath / "Assets", ec).generic_string();
        if (ec)
            relative = scriptPath.filename().string();

        result = {{"path", scriptPath.generic_string()},
                  {"relativePath", relative},
                  {"assetUuid", scriptAssetUuidForPath(manager, scriptPath)},
                  {"bytes", source.size()}};
        return true;
    }

    if (command.tool == "kemena_compile_script")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        kScriptManager *sm = worldScriptManager(manager);
        if (!sm)
        {
            error = "No AngelScript engine is available (open a project first).";
            return false;
        }

        fs::path scriptPath;
        if (!resolveScriptPath(manager, command.arguments.value("path", ""), scriptPath, error))
            return false;

        fs::path bytecodeDir = manager->projectPath / "Library" / "Scripts";
        std::error_code ec;
        fs::create_directories(bytecodeDir, ec);

        std::string assetUuid = scriptAssetUuidForPath(manager, scriptPath);
        std::string stem = assetUuid.empty() ? scriptPath.stem().string() : assetUuid;
        fs::path bytecodePath = bytecodeDir / (stem + ".kbc");

        std::size_t before = 0;
        if (manager->panelConsole)
            before = manager->panelConsole->getItems().size();

        const bool ok = sm->compileFileToBytecode(scriptPath.string(), bytecodePath.string());

        nlohmann::json messages = nlohmann::json::array();
        if (manager->panelConsole)
        {
            const auto &items = manager->panelConsole->getItems();
            for (std::size_t i = before; i < items.size(); ++i)
                messages.push_back({{"level", logLevelName(items[i].level)},
                                    {"text", items[i].text}});
        }

        result = {{"success", ok},
                  {"path", scriptPath.generic_string()},
                  {"bytecodePath", bytecodePath.generic_string()},
                  {"messages", messages}};
        return true;
    }

    if (command.tool == "kemena_attach_script")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string objectUuid = command.arguments.value("objectUuid", "");
        if (objectUuid.empty())
        {
            error = "Missing required argument 'objectUuid'.";
            return false;
        }
        kObject *object = manager->findObjectByUuid(objectUuid);
        if (!object)
        {
            error = "No scene object with UUID " + objectUuid + ".";
            return false;
        }

        fs::path scriptPath;
        if (!resolveScriptPath(manager, command.arguments.value("path", ""), scriptPath, error))
            return false;
        fs::path asPath;
        if (!logicToGeneratedScript(manager, scriptPath, asPath))
        {
            error = "Could not resolve a generated .as for the .logic asset (save it in the Script Editor first).";
            return false;
        }
        std::error_code ec;
        if (!fs::exists(asPath, ec))
        {
            error = "Script source does not exist: " + asPath.string();
            return false;
        }

        const bool active = command.arguments.value("active", true);
        kScript script;
        script.uuid = generateUuid();
        script.fileName = asPath.string();
        script.scriptUuid = scriptAssetUuidForPath(manager, asPath);
        script.isActive = active;

        object->addScript(script);
        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"objectUuid", objectUuid},
                  {"componentUuid", script.uuid},
                  {"scriptUuid", script.scriptUuid},
                  {"path", asPath.generic_string()},
                  {"active", active}};
        return true;
    }

    if (command.tool == "kemena_detach_script")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string objectUuid = command.arguments.value("objectUuid", "");
        const std::string componentUuid = command.arguments.value("componentUuid", "");
        if (objectUuid.empty() || componentUuid.empty())
        {
            error = "Missing required arguments 'objectUuid' and 'componentUuid'.";
            return false;
        }
        kObject *object = manager->findObjectByUuid(objectUuid);
        if (!object)
        {
            error = "No scene object with UUID " + objectUuid + ".";
            return false;
        }

        bool found = false;
        for (const kScript &script : object->getScripts())
        {
            if (script.uuid == componentUuid)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            error = "No script component with UUID " + componentUuid + " on that object.";
            return false;
        }

        object->removeScript(componentUuid);
        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"objectUuid", objectUuid}, {"componentUuid", componentUuid}, {"removed", true}};
        return true;
    }

    if (command.tool == "kemena_list_object_scripts")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string objectUuid = command.arguments.value("objectUuid", "");
        kObject *object = manager->findObjectByUuid(objectUuid);
        if (!object)
        {
            error = "No scene object with UUID " + objectUuid + ".";
            return false;
        }

        kScriptManager *sm = worldScriptManager(manager);
        nlohmann::json scripts = nlohmann::json::array();
        for (const kScript &script : object->getScripts())
        {
            nlohmann::json entry = scriptComponentJson(script);
            if (sm && sm->getInstance(script.uuid))
                entry["running"] = true;
            else
                entry["running"] = false;
            scripts.push_back(entry);
        }

        result = {{"objectUuid", objectUuid},
                  {"count", scripts.size()},
                  {"scripts", scripts}};
        return true;
    }

    if (command.tool == "kemena_set_script_active")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string objectUuid = command.arguments.value("objectUuid", "");
        const std::string componentUuid = command.arguments.value("componentUuid", "");
        if (objectUuid.empty() || componentUuid.empty())
        {
            error = "Missing required arguments 'objectUuid' and 'componentUuid'.";
            return false;
        }
        kObject *object = manager->findObjectByUuid(objectUuid);
        if (!object)
        {
            error = "No scene object with UUID " + objectUuid + ".";
            return false;
        }

        const bool active = command.arguments.value("active", true);
        bool found = false;
        for (kScript &script : object->getScripts())
        {
            if (script.uuid == componentUuid)
            {
                script.isActive = active;
                found = true;
                break;
            }
        }
        if (!found)
        {
            error = "No script component with UUID " + componentUuid + " on that object.";
            return false;
        }

        manager->projectSaved = false;
        result = {{"objectUuid", objectUuid},
                  {"componentUuid", componentUuid},
                  {"active", active}};
        return true;
    }

    // =======================================================================
    // Play-mode control
    // =======================================================================
    if (command.tool == "kemena_play_mode")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        if (!manager->panelGame)
        {
            error = "The Game panel is not available.";
            return false;
        }

        const std::string action = toLowerCopy(command.arguments.value("action", "status"));
        PanelGame *game = manager->panelGame;

        if (action == "play")
        {
            if (!manager->projectOpened)
            {
                error = "Open a project before starting play mode.";
                return false;
            }
            if (game->getPlayState() == GamePlayState::Stopped)
                game->pressPlay();
        }
        else if (action == "pause")
        {
            if (game->getPlayState() == GamePlayState::Playing)
                game->pressPause();
        }
        else if (action == "resume")
        {
            if (game->getPlayState() == GamePlayState::Paused)
                game->pressPause();
        }
        else if (action == "stop")
        {
            if (game->getPlayState() != GamePlayState::Stopped)
                game->pressStop();
        }
        else if (action != "status")
        {
            error = "Unknown play-mode action '" + action +
                    "'. Expected play, pause, resume, stop or status.";
            return false;
        }

        result = {{"state", playStateName(game->getPlayState())},
                  {"particles", particleRuntimeJson(manager->getWorld())}};
        return true;
    }

    // =======================================================================
    // Scene object editing
    // =======================================================================
    if (command.tool == "kemena_create_object")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }

        // Validate optional arguments before touching the scene so a rejected
        // call cannot leave a half-created object behind.
        kVec3 requestedPosition;
        const bool hasPosition = command.arguments.contains("position");
        if (hasPosition && !readVec3(command.arguments["position"], requestedPosition))
        {
            error = "Invalid 'position' (expected [x, y, z]).";
            return false;
        }
        kObject *requestedParent = nullptr;
        if (command.arguments.contains("parentUuid"))
        {
            const std::string parentUuid = command.arguments.value("parentUuid", std::string());
            if (!parentUuid.empty())
            {
                requestedParent = manager->findObjectByUuid(parentUuid);
                if (!requestedParent)
                {
                    error = "No scene object with UUID " + parentUuid + " to parent under.";
                    return false;
                }
            }
        }

        const std::string type = toLowerCopy(command.arguments.value("type", "empty"));
        if (type == "empty" || type.empty())
            manager->createEmpty();
        else if (type == "cube")
            manager->createMeshPrimitive(kMeshGenerator::generateCube(), "Cube");
        else if (type == "sphere")
            manager->createMeshPrimitive(kMeshGenerator::generateSphere(), "Sphere");
        else if (type == "capsule")
            manager->createMeshPrimitive(kMeshGenerator::generateCapsule(), "Capsule");
        else if (type == "cylinder")
            manager->createMeshPrimitive(kMeshGenerator::generateCylinder(), "Cylinder");
        else if (type == "plane")
            manager->createMeshPrimitive(kMeshGenerator::generatePlane(), "Plane");
        else if (type == "sun" || type == "directional")
            manager->createLight(LIGHT_TYPE_SUN);
        else if (type == "pointlight" || type == "point")
            manager->createLight(LIGHT_TYPE_POINT);
        else if (type == "spotlight" || type == "spot")
            manager->createLight(LIGHT_TYPE_SPOT);
        else if (type == "camera")
            manager->createCamera();
        else if (type == "audio")
            manager->createAudio();
        else
        {
            error = "Unknown object type '" + type + "'.";
            return false;
        }

        kObject *object = manager->selectedObject;
        if (!object)
        {
            error = "Object creation failed.";
            return false;
        }

        if (command.arguments.contains("name"))
        {
            const std::string name = command.arguments.value("name", std::string());
            if (!name.empty())
                object->setName(name);
        }

        if (hasPosition)
            object->setPositionForced(requestedPosition);

        if (requestedParent)
            object->setParentKeepTransform(requestedParent);

        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"object", objectJson(object)}};
        return true;
    }

    if (command.tool == "kemena_instantiate_prefab")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }

        fs::path prefabPath;
        if (!resolveAssetPath(manager, command.arguments.value("path", ""), ".prefab",
                              prefabPath, error))
            return false;

        kObject *root = manager->instantiatePrefabInScene(prefabPath);
        if (!root)
        {
            error = "Could not instantiate prefab: " + prefabPath.string();
            return false;
        }

        if (command.arguments.contains("name"))
        {
            const std::string name = command.arguments.value("name", std::string());
            if (!name.empty())
                root->setName(name);
        }
        if (command.arguments.contains("position"))
        {
            kVec3 position;
            if (!readVec3(command.arguments["position"], position))
            {
                error = "Invalid 'position' (expected [x, y, z]).";
                return false;
            }
            root->setPositionForced(position);
        }
        if (command.arguments.contains("rotationEuler"))
        {
            kVec3 rotation;
            if (!readVec3(command.arguments["rotationEuler"], rotation))
            {
                error = "Invalid 'rotationEuler' (expected [x, y, z] in degrees).";
                return false;
            }
            root->setRotationForced(kQuat(glm::radians(rotation)));
        }

        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"object", objectJson(root)}};
        return true;
    }

    if (command.tool == "kemena_create_terrain")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }

        manager->createTerrain();
        kObject *terrain = manager->selectedObject;
        if (!terrain)
        {
            error = "Terrain creation failed.";
            return false;
        }

        manager->projectSaved = false;
        manager->refreshWindowTitle();

        result = {{"object", objectJson(terrain)}};
        return true;
    }

    if (command.tool == "kemena_create_material")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }

        const std::string name = command.arguments.value("name", "");
        if (name.empty())
        {
            error = "Missing required argument 'name'.";
            return false;
        }
        std::string safeName;
        for (char c : name)
            safeName += (c == '/' || c == '\\' || c == ':') ? '_' : c;

        nlohmann::json color = command.arguments.value(
            "color", nlohmann::json::array({1.0, 1.0, 1.0}));
        if (!color.is_array() || color.size() != 3)
        {
            error = "Invalid 'color' (expected [r, g, b]).";
            return false;
        }

        const double metallic = command.arguments.value("metallic", 0.0);
        const double roughness = command.arguments.value("roughness", 0.6);
        const double tiling = command.arguments.value("tiling", 1.0);

        std::string textureUuid;
        if (command.arguments.contains("texture"))
        {
            const std::string texturePath = command.arguments.value("texture", "");
            if (!texturePath.empty() &&
                !findAssetUuidByPath(manager, texturePath, textureUuid))
            {
                error = "Texture asset not found: " + texturePath;
                return false;
            }
        }

        std::error_code ec;
        fs::path materialPath = manager->projectPath / "Assets" / (safeName + ".mat");
        fs::create_directories(materialPath.parent_path(), ec);

        nlohmann::json material;
        material["uuid"] = generateUuid();
        material["shader"] = "Phong";
        material["diffuse"] = {color[0], color[1], color[2]};
        material["ambient"] = {1.0, 1.0, 1.0};
        material["specular"] = {1.0, 1.0, 1.0};
        material["emissive"] = {0.0, 0.0, 0.0};
        material["emissive_power"] = 1.0;
        material["shininess"] = 32.0;
        material["metallic"] = metallic;
        material["roughness"] = roughness;
        material["glossiness"] = 1.0;
        material["uv_tiling"] = {tiling, tiling};
        material["transparent"] = 0;
        material["single_sided"] = false;
        material["cull_back"] = true;
        material["texture_albedo"] = textureUuid;
        material["texture_normal"] = "";
        material["texture_specular"] = "";
        material["texture_glossiness"] = "";
        material["texture_metallic_roughness"] = "";
        material["texture_ao"] = "";
        material["texture_emissive"] = "";

        // The PBR shader reads the "params" block; a top-level texture_albedo
        // alone renders flat, so write the maps there as well.
        material["params"] = {
            {"albedoMap", textureUuid},
            {"normalMap", ""},
            {"metalRoughAOMap", ""},
            {"emissiveMap", ""},
            {"specularMap", ""},
            {"glossinessMap", ""},
            {"material.diffuse", {color[0], color[1], color[2]}},
            {"material.emissive", {0.0, 0.0, 0.0}},
            {"material.emissivePower", 1.0},
            {"material.metallic", metallic},
            {"material.roughness", roughness},
            {"material.metallicColor", {metallic, metallic, metallic}},
            {"material.roughnessColor", {roughness, roughness, roughness}},
            {"material.tiling", {tiling, tiling}}};
        material["shader"] = "PBR";

        std::ofstream out(materialPath, std::ios::trunc);
        if (!out.is_open())
        {
            error = "Could not write material: " + materialPath.string();
            return false;
        }
        out << material.dump(2) << std::endl;
        out.close();

        manager->checkAssetChange();
        manager->projectSaved = false;

        result = {{"path", materialPath.generic_string()},
                  {"uuid", material["uuid"]},
                  {"textureUuid", textureUuid}};
        return true;
    }

    if (command.tool == "kemena_set_material")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }

        fs::path materialPath;
        if (!resolveAssetPath(manager, command.arguments.value("path", ""), ".mat",
                              materialPath, error))
            return false;

        // Record the *asset-registry* UUID for the material path: that is the key
        // reapplyStoredMaterials() looks up when the world reloads. The .mat
        // JSON's own uuid is only a fallback (and usually differs from the
        // registry uuid), which is why assignments used to vanish on reload.
        std::string materialUuid;
        {
            std::error_code ec;
            const std::string relative =
                fs::relative(materialPath, manager->projectPath / "Assets", ec).generic_string();
            if (ec || !findAssetUuidByPath(manager, relative, materialUuid))
            {
                std::ifstream in(materialPath);
                if (in.is_open())
                {
                    nlohmann::json matJson = nlohmann::json::parse(in, nullptr, false);
                    if (!matJson.is_discarded() && matJson.is_object())
                        materialUuid = matJson.value("uuid", std::string());
                }
            }
        }
        if (!manager->applyMaterialToObject(object, materialPath, materialUuid))
        {
            error = "Could not apply material '" + materialPath.string() +
                    "' (terrain tiles own their own material).";
            return false;
        }

        manager->projectSaved = false;
        result = {{"uuid", uuid}, {"material", materialPath.generic_string()}};
        return true;
    }

    if (command.tool == "kemena_set_character")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        if (!object->getHasCharacterDesc())
        {
            error = "Object '" + object->getName() + "' has no character controller.";
            return false;
        }

        kCharacterControllerDesc &desc = object->getCharacterDesc();
        bool changed = false;
        if (command.arguments.contains("gravityFactor"))
        {
            desc.gravityFactor = command.arguments.value("gravityFactor", 1.0f);
            changed = true;
        }
        if (command.arguments.contains("height"))
        {
            desc.height = command.arguments.value("height", 1.8f);
            changed = true;
        }
        if (command.arguments.contains("radius"))
        {
            desc.radius = command.arguments.value("radius", 0.3f);
            changed = true;
        }
        if (command.arguments.contains("mass"))
        {
            desc.mass = command.arguments.value("mass", 80.0f);
            changed = true;
        }
        if (command.arguments.contains("friction"))
        {
            desc.friction = command.arguments.value("friction", 0.5f);
            changed = true;
        }
        if (command.arguments.contains("stepHeight"))
        {
            desc.stepHeight = command.arguments.value("stepHeight", 0.3f);
            changed = true;
        }
        if (command.arguments.contains("slopeLimit"))
        {
            desc.slopeLimit = command.arguments.value("slopeLimit", 45.0f);
            changed = true;
        }
        if (!changed)
        {
            error = "Provide at least one character setting.";
            return false;
        }

        manager->projectSaved = false;
        result = {{"uuid", uuid},
                  {"gravityFactor", desc.gravityFactor},
                  {"height", desc.height},
                  {"radius", desc.radius}};
        return true;
    }

    if (command.tool == "kemena_set_editor_camera")
    {
        if (!manager || !manager->editorCamera)
        {
            error = "The editor camera is not available.";
            return false;
        }

        bool changed = false;
        if (command.arguments.contains("position"))
        {
            kVec3 position;
            if (!readVec3(command.arguments["position"], position))
            {
                error = "Invalid 'position' (expected [x, y, z]).";
                return false;
            }
            manager->editorCamera->setPosition(position);
            changed = true;
        }
        if (command.arguments.contains("lookAt"))
        {
            kVec3 target;
            if (!readVec3(command.arguments["lookAt"], target))
            {
                error = "Invalid 'lookAt' (expected [x, y, z]).";
                return false;
            }
            manager->editorCamera->setLookAt(target);
            changed = true;
        }
        if (!changed)
        {
            error = "Provide 'position' and/or 'lookAt'.";
            return false;
        }

        result = {{"position", vec3Json(manager->editorCamera->getPosition())}};
        return true;
    }

    if (command.tool == "kemena_set_scene_lighting")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        kScene *scene = manager->getScene();
        if (!scene)
        {
            error = "No active scene.";
            return false;
        }

        bool changed = false;
        if (command.arguments.contains("ambient"))
        {
            kVec3 ambient;
            if (!readVec3(command.arguments["ambient"], ambient))
            {
                error = "Invalid 'ambient' (expected [r, g, b]).";
                return false;
            }
            scene->setAmbientLightColor(ambient);
            changed = true;
        }
        if (command.arguments.contains("shadows"))
        {
            scene->setShadowsEnabled(command.arguments.value("shadows", true));
            changed = true;
        }
        if (command.arguments.contains("skyboxAmbient"))
        {
            scene->setSkyboxAmbientEnabled(command.arguments.value("skyboxAmbient", false));
            changed = true;
        }

        if (!changed)
        {
            error = "Provide at least one of ambient, shadows, skyboxAmbient.";
            return false;
        }

        manager->projectSaved = false;
        result = {{"ambient", vec3Json(scene->getAmbientLightColor())},
                  {"shadows", scene->getShadowsEnabled()},
                  {"skyboxAmbient", scene->getSkyboxAmbientEnabled()}};
        return true;
    }

    if (command.tool == "kemena_set_screen_effects")
    {
        if (!manager || !manager->getWorld())
        {
            error = "No world is open.";
            return false;
        }

        // Effects are camera-owned. Target the requested camera UUID, else the
        // Game panel's default camera, else the first camera in the world.
        kCamera *camera = nullptr;
        const std::string camUuid = command.arguments.value("cameraUuid", std::string());
        if (!camUuid.empty())
        {
            for (kCamera *cam : manager->getWorld()->getCameras())
            {
                if (cam != nullptr && cam->getUuid() == camUuid)
                {
                    camera = cam;
                    break;
                }
            }
        }
        if (camera == nullptr)
            camera = manager->defaultGameCamera;
        if (camera == nullptr)
        {
            for (kCamera *cam : manager->getWorld()->getCameras())
            {
                if (cam != nullptr && cam != manager->editorCamera)
                {
                    camera = cam;
                    break;
                }
            }
        }
        if (camera == nullptr)
        {
            error = "No game camera exists in this world.";
            return false;
        }

        kCamera::kScreenEffects fx = camera->getScreenEffects();
        if (command.arguments.contains("ssao")) fx.ssao = command.arguments.value("ssao", false);
        if (command.arguments.contains("ssr")) fx.ssr = command.arguments.value("ssr", false);
        if (command.arguments.contains("ssrPlanarReflection"))
            fx.ssrPlanarReflection = command.arguments.value("ssrPlanarReflection", fx.ssrPlanarReflection);
        if (command.arguments.contains("ssgi")) fx.ssgi = command.arguments.value("ssgi", false);
        if (command.arguments.contains("hdr")) fx.hdr = command.arguments.value("hdr", false);
        if (command.arguments.contains("exposure"))
            fx.exposure = command.arguments.value("exposure", fx.exposure);
        if (command.arguments.contains("ssaoRadius"))
            fx.ssaoRadius = command.arguments.value("ssaoRadius", fx.ssaoRadius);
        if (command.arguments.contains("ssaoIntensity"))
            fx.ssaoIntensity = command.arguments.value("ssaoIntensity", fx.ssaoIntensity);
        if (command.arguments.contains("ssrMaxDistance"))
            fx.ssrMaxDistance = command.arguments.value("ssrMaxDistance", fx.ssrMaxDistance);
        if (command.arguments.contains("ssrSteps"))
            fx.ssrSteps = command.arguments.value("ssrSteps", fx.ssrSteps);
        if (command.arguments.contains("ssgiRadius"))
            fx.ssgiRadius = command.arguments.value("ssgiRadius", fx.ssgiRadius);
        if (command.arguments.contains("ssgiIntensity"))
            fx.ssgiIntensity = command.arguments.value("ssgiIntensity", fx.ssgiIntensity);
        if (command.arguments.contains("ssaoResolution"))
            fx.ssaoResolution = command.arguments.value("ssaoResolution", fx.ssaoResolution);
        if (command.arguments.contains("ssaoBlur"))
            fx.ssaoBlur = command.arguments.value("ssaoBlur", fx.ssaoBlur);
        if (command.arguments.contains("ssgiResolution"))
            fx.ssgiResolution = command.arguments.value("ssgiResolution", fx.ssgiResolution);
        if (command.arguments.contains("ssgiBlur"))
            fx.ssgiBlur = command.arguments.value("ssgiBlur", fx.ssgiBlur);
        if (command.arguments.contains("ssgiRays"))
            fx.ssgiRays = command.arguments.value("ssgiRays", fx.ssgiRays);
        if (command.arguments.contains("ssgiSteps"))
            fx.ssgiSteps = command.arguments.value("ssgiSteps", fx.ssgiSteps);
        if (command.arguments.contains("ssrResolution"))
            fx.ssrResolution = command.arguments.value("ssrResolution", fx.ssrResolution);
        if (command.arguments.contains("ssrBlur"))
            fx.ssrBlur = command.arguments.value("ssrBlur", fx.ssrBlur);
        if (command.arguments.contains("ssrIntensity"))
            fx.ssrIntensity = command.arguments.value("ssrIntensity", fx.ssrIntensity);
        if (command.arguments.contains("ssrThickness"))
            fx.ssrThickness = command.arguments.value("ssrThickness", fx.ssrThickness);
        if (command.arguments.contains("ssrEdgeFade"))
            fx.ssrEdgeFade = command.arguments.value("ssrEdgeFade", fx.ssrEdgeFade);
        if (command.arguments.contains("contactShadows"))
            fx.contactShadows = command.arguments.value("contactShadows", fx.contactShadows);
        if (command.arguments.contains("contactShadowDistance"))
            fx.contactShadowDistance = command.arguments.value("contactShadowDistance", fx.contactShadowDistance);
        if (command.arguments.contains("contactShadowIntensity"))
            fx.contactShadowIntensity = command.arguments.value("contactShadowIntensity", fx.contactShadowIntensity);
        if (command.arguments.contains("contactShadowThickness"))
            fx.contactShadowThickness = command.arguments.value("contactShadowThickness", fx.contactShadowThickness);
        if (command.arguments.contains("contactShadowSteps"))
            fx.contactShadowSteps = command.arguments.value("contactShadowSteps", fx.contactShadowSteps);
        if (command.arguments.contains("bloom"))
            fx.bloom = command.arguments.value("bloom", fx.bloom);
        if (command.arguments.contains("bloomThreshold"))
            fx.bloomThreshold = command.arguments.value("bloomThreshold", fx.bloomThreshold);
        if (command.arguments.contains("bloomIntensity"))
            fx.bloomIntensity = command.arguments.value("bloomIntensity", fx.bloomIntensity);
        if (command.arguments.contains("bloomRadius"))
            fx.bloomRadius = command.arguments.value("bloomRadius", fx.bloomRadius);
        if (command.arguments.contains("bloomResolution"))
            fx.bloomResolution = command.arguments.value("bloomResolution", fx.bloomResolution);
        if (command.arguments.contains("lensFlare"))
            fx.lensFlare = command.arguments.value("lensFlare", fx.lensFlare);
        if (command.arguments.contains("lensFlareIntensity"))
            fx.lensFlareIntensity = command.arguments.value("lensFlareIntensity", fx.lensFlareIntensity);
        if (command.arguments.contains("lensFlareGhosts"))
            fx.lensFlareGhosts = command.arguments.value("lensFlareGhosts", fx.lensFlareGhosts);
        if (command.arguments.contains("lensFlareSpread"))
            fx.lensFlareSpread = command.arguments.value("lensFlareSpread", fx.lensFlareSpread);
        if (command.arguments.contains("lensDirt"))
            fx.lensDirt = command.arguments.value("lensDirt", fx.lensDirt);
        if (command.arguments.contains("lensDirtIntensity"))
            fx.lensDirtIntensity = command.arguments.value("lensDirtIntensity", fx.lensDirtIntensity);
        if (command.arguments.contains("lensDirtScale"))
            fx.lensDirtScale = command.arguments.value("lensDirtScale", fx.lensDirtScale);
        if (command.arguments.contains("waterDrops"))
            fx.waterDrops = command.arguments.value("waterDrops", fx.waterDrops);
        if (command.arguments.contains("waterDropIntensity"))
            fx.waterDropIntensity = command.arguments.value("waterDropIntensity", fx.waterDropIntensity);
        if (command.arguments.contains("waterDropDensity"))
            fx.waterDropDensity = command.arguments.value("waterDropDensity", fx.waterDropDensity);
        if (command.arguments.contains("waterDropSpeed"))
            fx.waterDropSpeed = command.arguments.value("waterDropSpeed", fx.waterDropSpeed);
        if (command.arguments.contains("waterRain"))
            fx.waterRain = command.arguments.value("waterRain", fx.waterRain);
        if (command.arguments.contains("depthOfField"))
            fx.depthOfField = command.arguments.value("depthOfField", fx.depthOfField);
        if (command.arguments.contains("dofFocusDistance"))
            fx.dofFocusDistance = command.arguments.value("dofFocusDistance", fx.dofFocusDistance);
        if (command.arguments.contains("dofFocusRange"))
            fx.dofFocusRange = command.arguments.value("dofFocusRange", fx.dofFocusRange);
        if (command.arguments.contains("dofIntensity"))
            fx.dofIntensity = command.arguments.value("dofIntensity", fx.dofIntensity);
        if (command.arguments.contains("dofSamples"))
            fx.dofSamples = command.arguments.value("dofSamples", fx.dofSamples);
        if (command.arguments.contains("motionBlur"))
            fx.motionBlur = command.arguments.value("motionBlur", fx.motionBlur);
        if (command.arguments.contains("motionBlurStrength"))
            fx.motionBlurStrength = command.arguments.value("motionBlurStrength", fx.motionBlurStrength);
        if (command.arguments.contains("motionBlurSamples"))
            fx.motionBlurSamples = command.arguments.value("motionBlurSamples", fx.motionBlurSamples);
        if (command.arguments.contains("fogScattering"))
            fx.fogScattering = command.arguments.value("fogScattering", fx.fogScattering);
        if (command.arguments.contains("fogDensity"))
            fx.fogDensity = command.arguments.value("fogDensity", fx.fogDensity);
        if (command.arguments.contains("fogStart"))
            fx.fogStart = command.arguments.value("fogStart", fx.fogStart);
        if (command.arguments.contains("fogIntensity"))
            fx.fogIntensity = command.arguments.value("fogIntensity", fx.fogIntensity);
        if (command.arguments.contains("fogAnisotropy"))
            fx.fogAnisotropy = command.arguments.value("fogAnisotropy", fx.fogAnisotropy);
        if (command.arguments.contains("fogSunStrength"))
            fx.fogSunStrength = command.arguments.value("fogSunStrength", fx.fogSunStrength);
        if (command.arguments.contains("fogColor"))
        {
            const auto &color = command.arguments["fogColor"];
            if (color.is_array() && color.size() >= 3)
            {
                fx.fogColorR = color[0].get<float>();
                fx.fogColorG = color[1].get<float>();
                fx.fogColorB = color[2].get<float>();
            }
        }
        if (command.arguments.contains("fogVolumetric"))
            fx.fogVolumetric = command.arguments.value("fogVolumetric", fx.fogVolumetric);
        if (command.arguments.contains("fogNoiseScale"))
            fx.fogNoiseScale = command.arguments.value("fogNoiseScale", fx.fogNoiseScale);
        if (command.arguments.contains("fogNoiseStrength"))
            fx.fogNoiseStrength = command.arguments.value("fogNoiseStrength", fx.fogNoiseStrength);
        if (command.arguments.contains("fogNoiseSpeed"))
            fx.fogNoiseSpeed = command.arguments.value("fogNoiseSpeed", fx.fogNoiseSpeed);
        if (command.arguments.contains("fogHeightFalloff"))
            fx.fogHeightFalloff = command.arguments.value("fogHeightFalloff", fx.fogHeightFalloff);
        if (command.arguments.contains("fogMaxDistance"))
            fx.fogMaxDistance = command.arguments.value("fogMaxDistance", fx.fogMaxDistance);
        if (command.arguments.contains("fogSteps"))
            fx.fogSteps = command.arguments.value("fogSteps", fx.fogSteps);
        if (command.arguments.contains("fogLightStrength"))
            fx.fogLightStrength = command.arguments.value("fogLightStrength", fx.fogLightStrength);
        if (command.arguments.contains("refraction"))
            fx.refraction = command.arguments.value("refraction", fx.refraction);
        if (command.arguments.contains("refractionStrength"))
            fx.refractionStrength = command.arguments.value("refractionStrength", fx.refractionStrength);
        if (command.arguments.contains("refractionScale"))
            fx.refractionScale = command.arguments.value("refractionScale", fx.refractionScale);
        if (command.arguments.contains("refractionSpeed"))
            fx.refractionSpeed = command.arguments.value("refractionSpeed", fx.refractionSpeed);
        if (command.arguments.contains("subsurface"))
            fx.subsurface = command.arguments.value("subsurface", fx.subsurface);
        if (command.arguments.contains("sssStrength"))
            fx.sssStrength = command.arguments.value("sssStrength", fx.sssStrength);
        if (command.arguments.contains("sssRadius"))
            fx.sssRadius = command.arguments.value("sssRadius", fx.sssRadius);
        if (command.arguments.contains("sssSamples"))
            fx.sssSamples = command.arguments.value("sssSamples", fx.sssSamples);
        if (command.arguments.contains("sssColor"))
        {
            const auto &color = command.arguments["sssColor"];
            if (color.is_array() && color.size() >= 3)
            {
                fx.sssColorR = color[0].get<float>();
                fx.sssColorG = color[1].get<float>();
                fx.sssColorB = color[2].get<float>();
            }
        }
        if (command.arguments.contains("vignette"))
            fx.vignette = command.arguments.value("vignette", fx.vignette);
        if (command.arguments.contains("vignetteStrength"))
            fx.vignetteStrength = command.arguments.value("vignetteStrength", fx.vignetteStrength);
        if (command.arguments.contains("vignetteRadius"))
            fx.vignetteRadius = command.arguments.value("vignetteRadius", fx.vignetteRadius);
        if (command.arguments.contains("vignetteSoftness"))
            fx.vignetteSoftness = command.arguments.value("vignetteSoftness", fx.vignetteSoftness);
        if (command.arguments.contains("fisheye"))
            fx.fisheye = command.arguments.value("fisheye", fx.fisheye);
        if (command.arguments.contains("fisheyeStrength"))
            fx.fisheyeStrength = command.arguments.value("fisheyeStrength", fx.fisheyeStrength);
        if (command.arguments.contains("fxaa"))
            fx.fxaa = command.arguments.value("fxaa", fx.fxaa);
        if (command.arguments.contains("taa"))
            fx.taa = command.arguments.value("taa", fx.taa);
        if (command.arguments.contains("taaBlend"))
            fx.taaBlend = command.arguments.value("taaBlend", fx.taaBlend);
        if (command.arguments.contains("chromaticAberration"))
            fx.chromaticAberration = command.arguments.value("chromaticAberration", fx.chromaticAberration);
        if (command.arguments.contains("chromaticAberrationIntensity"))
            fx.chromaticAberrationIntensity = command.arguments.value("chromaticAberrationIntensity", fx.chromaticAberrationIntensity);
        if (command.arguments.contains("filmGrain"))
            fx.filmGrain = command.arguments.value("filmGrain", fx.filmGrain);
        if (command.arguments.contains("filmGrainIntensity"))
            fx.filmGrainIntensity = command.arguments.value("filmGrainIntensity", fx.filmGrainIntensity);
        if (command.arguments.contains("filmGrainSize"))
            fx.filmGrainSize = command.arguments.value("filmGrainSize", fx.filmGrainSize);
        if (command.arguments.contains("filmGrainSpeed"))
            fx.filmGrainSpeed = command.arguments.value("filmGrainSpeed", fx.filmGrainSpeed);
        if (command.arguments.contains("godRays"))
            fx.godRays = command.arguments.value("godRays", fx.godRays);
        if (command.arguments.contains("godRayIntensity"))
            fx.godRayIntensity = command.arguments.value("godRayIntensity", fx.godRayIntensity);
        if (command.arguments.contains("godRayThreshold"))
            fx.godRayThreshold = command.arguments.value("godRayThreshold", fx.godRayThreshold);
        if (command.arguments.contains("godRayDecay"))
            fx.godRayDecay = command.arguments.value("godRayDecay", fx.godRayDecay);
        if (command.arguments.contains("godRaySamples"))
            fx.godRaySamples = command.arguments.value("godRaySamples", fx.godRaySamples);
        if (command.arguments.contains("godRayResolution"))
            fx.godRayResolution = command.arguments.value("godRayResolution", fx.godRayResolution);
        if (command.arguments.contains("autoExposure"))
            fx.autoExposure = command.arguments.value("autoExposure", fx.autoExposure);
        if (command.arguments.contains("autoExposureKey"))
            fx.autoExposureKey = command.arguments.value("autoExposureKey", fx.autoExposureKey);
        if (command.arguments.contains("autoExposureMin"))
            fx.autoExposureMin = command.arguments.value("autoExposureMin", fx.autoExposureMin);
        if (command.arguments.contains("autoExposureMax"))
            fx.autoExposureMax = command.arguments.value("autoExposureMax", fx.autoExposureMax);
        if (command.arguments.contains("autoExposureSpeed"))
            fx.autoExposureSpeed = command.arguments.value("autoExposureSpeed", fx.autoExposureSpeed);
        if (command.arguments.contains("toneMap"))
            fx.toneMap = command.arguments.value("toneMap", fx.toneMap);
        if (command.arguments.contains("toneMapBrightness"))
            fx.toneMapBrightness = command.arguments.value("toneMapBrightness", fx.toneMapBrightness);
        if (command.arguments.contains("toneMapContrast"))
            fx.toneMapContrast = command.arguments.value("toneMapContrast", fx.toneMapContrast);
        if (command.arguments.contains("toneMapSaturation"))
            fx.toneMapSaturation = command.arguments.value("toneMapSaturation", fx.toneMapSaturation);
        if (command.arguments.contains("toneMapHue"))
            fx.toneMapHue = command.arguments.value("toneMapHue", fx.toneMapHue);
        if (command.arguments.contains("toneMapGamma"))
            fx.toneMapGamma = command.arguments.value("toneMapGamma", fx.toneMapGamma);
        if (command.arguments.contains("toneMapBlack"))
            fx.toneMapBlack = command.arguments.value("toneMapBlack", fx.toneMapBlack);
        if (command.arguments.contains("toneMapWhite"))
            fx.toneMapWhite = command.arguments.value("toneMapWhite", fx.toneMapWhite);
        if (command.arguments.contains("toneMapColor"))
        {
            const auto &color = command.arguments["toneMapColor"];
            if (color.is_array() && color.size() >= 3)
            {
                fx.toneMapColorR = color[0].get<float>();
                fx.toneMapColorG = color[1].get<float>();
                fx.toneMapColorB = color[2].get<float>();
            }
        }
        camera->setScreenEffects(fx);
        manager->projectSaved = false;

        result = {{"camera", camera->getName()},
                  {"cameraUuid", camera->getUuid()},
                  {"ssao", fx.ssao}, {"ssr", fx.ssr},
                  {"ssrPlanarReflection", fx.ssrPlanarReflection}, {"ssgi", fx.ssgi},
                  {"hdr", fx.hdr}, {"exposure", fx.exposure},
                  {"ssaoRadius", fx.ssaoRadius},
                  {"ssaoIntensity", fx.ssaoIntensity},
                  {"ssrMaxDistance", fx.ssrMaxDistance},
                  {"ssrSteps", fx.ssrSteps},
                  {"ssgiRadius", fx.ssgiRadius},
                  {"ssgiIntensity", fx.ssgiIntensity},
                  {"ssaoResolution", fx.ssaoResolution},
                  {"ssaoBlur", fx.ssaoBlur},
                  {"ssgiResolution", fx.ssgiResolution},
                  {"ssgiBlur", fx.ssgiBlur},
                  {"ssgiRays", fx.ssgiRays},
                  {"ssgiSteps", fx.ssgiSteps},
                  {"ssrResolution", fx.ssrResolution},
                  {"ssrBlur", fx.ssrBlur},
                  {"ssrIntensity", fx.ssrIntensity},
                  {"ssrThickness", fx.ssrThickness},
                  {"ssrEdgeFade", fx.ssrEdgeFade},
                  {"contactShadows", fx.contactShadows},
                  {"contactShadowDistance", fx.contactShadowDistance},
                  {"contactShadowIntensity", fx.contactShadowIntensity},
                  {"contactShadowThickness", fx.contactShadowThickness},
                  {"contactShadowSteps", fx.contactShadowSteps},
                  {"bloom", fx.bloom},
                  {"bloomThreshold", fx.bloomThreshold},
                  {"bloomIntensity", fx.bloomIntensity},
                  {"bloomRadius", fx.bloomRadius},
                  {"bloomResolution", fx.bloomResolution},
                  {"lensFlare", fx.lensFlare},
                  {"lensFlareIntensity", fx.lensFlareIntensity},
                  {"lensFlareGhosts", fx.lensFlareGhosts},
                  {"lensFlareSpread", fx.lensFlareSpread},
                  {"lensDirt", fx.lensDirt},
                  {"lensDirtIntensity", fx.lensDirtIntensity},
                  {"lensDirtScale", fx.lensDirtScale},
                  {"waterDrops", fx.waterDrops},
                  {"waterDropIntensity", fx.waterDropIntensity},
                  {"waterDropDensity", fx.waterDropDensity},
                  {"waterDropSpeed", fx.waterDropSpeed},
                  {"waterRain", fx.waterRain},
                  {"depthOfField", fx.depthOfField},
                  {"dofFocusDistance", fx.dofFocusDistance},
                  {"dofFocusRange", fx.dofFocusRange},
                  {"dofIntensity", fx.dofIntensity},
                  {"dofSamples", fx.dofSamples},
                  {"motionBlur", fx.motionBlur},
                  {"motionBlurStrength", fx.motionBlurStrength},
                  {"motionBlurSamples", fx.motionBlurSamples},
                  {"fogScattering", fx.fogScattering},
                  {"fogDensity", fx.fogDensity},
                  {"fogStart", fx.fogStart},
                  {"fogIntensity", fx.fogIntensity},
                  {"fogAnisotropy", fx.fogAnisotropy},
                  {"fogSunStrength", fx.fogSunStrength},
                  {"fogColor", {fx.fogColorR, fx.fogColorG, fx.fogColorB}},
                  {"fogVolumetric", fx.fogVolumetric},
                  {"fogNoiseScale", fx.fogNoiseScale},
                  {"fogNoiseStrength", fx.fogNoiseStrength},
                  {"fogNoiseSpeed", fx.fogNoiseSpeed},
                  {"fogHeightFalloff", fx.fogHeightFalloff},
                  {"fogMaxDistance", fx.fogMaxDistance},
                  {"fogSteps", fx.fogSteps},
                  {"fogLightStrength", fx.fogLightStrength},
                  {"refraction", fx.refraction},
                  {"refractionStrength", fx.refractionStrength},
                  {"refractionScale", fx.refractionScale},
                  {"refractionSpeed", fx.refractionSpeed},
                  {"subsurface", fx.subsurface},
                  {"sssStrength", fx.sssStrength},
                  {"sssRadius", fx.sssRadius},
                  {"sssSamples", fx.sssSamples},
                  {"sssColor", {fx.sssColorR, fx.sssColorG, fx.sssColorB}},
                  {"vignette", fx.vignette},
                  {"vignetteStrength", fx.vignetteStrength},
                  {"vignetteRadius", fx.vignetteRadius},
                  {"vignetteSoftness", fx.vignetteSoftness},
                  {"fisheye", fx.fisheye},
                  {"fisheyeStrength", fx.fisheyeStrength},
                  {"fxaa", fx.fxaa},
                  {"taa", fx.taa},
                  {"taaBlend", fx.taaBlend},
                  {"chromaticAberration", fx.chromaticAberration},
                  {"chromaticAberrationIntensity", fx.chromaticAberrationIntensity},
                  {"filmGrain", fx.filmGrain},
                  {"filmGrainIntensity", fx.filmGrainIntensity},
                  {"filmGrainSize", fx.filmGrainSize},
                  {"filmGrainSpeed", fx.filmGrainSpeed},
                  {"godRays", fx.godRays},
                  {"godRayIntensity", fx.godRayIntensity},
                  {"godRayThreshold", fx.godRayThreshold},
                  {"godRayDecay", fx.godRayDecay},
                  {"godRaySamples", fx.godRaySamples},
                  {"godRayResolution", fx.godRayResolution},
                  {"autoExposure", fx.autoExposure},
                  {"autoExposureKey", fx.autoExposureKey},
                  {"autoExposureMin", fx.autoExposureMin},
                  {"autoExposureMax", fx.autoExposureMax},
                  {"autoExposureSpeed", fx.autoExposureSpeed},
                  {"toneMap", fx.toneMap},
                  {"toneMapBrightness", fx.toneMapBrightness},
                  {"toneMapContrast", fx.toneMapContrast},
                  {"toneMapSaturation", fx.toneMapSaturation},
                  {"toneMapHue", fx.toneMapHue},
                  {"toneMapGamma", fx.toneMapGamma},
                  {"toneMapBlack", fx.toneMapBlack},
                  {"toneMapWhite", fx.toneMapWhite},
                  {"toneMapColor", {fx.toneMapColorR, fx.toneMapColorG, fx.toneMapColorB}}};
        return true;
    }
    if (command.tool == "kemena_screenshot")
    {
        if (!manager || !manager->getRenderer())
        {
            error = "The world renderer is not available.";
            return false;
        }
        std::string path = command.arguments.value("path", "");
        if (path.empty())
            path = "mcp_screenshot.png";

        const std::string view = toLowerCopy(command.arguments.value("view", "world"));
        kRenderer *target = manager->getRenderer();
        if (view == "game" && manager->gameRenderer != nullptr)
            target = manager->gameRenderer;
        else if (view == "particle" && manager->particleRenderer != nullptr)
            target = manager->particleRenderer;
        if (target == nullptr)
        {
            error = "The requested renderer is not available.";
            return false;
        }

        const bool raw = command.arguments.value("raw", false);
        if (!target->saveFboToPng(path, !raw))
        {
            error = "Could not save screenshot (is the screen buffer enabled?).";
            return false;
        }

        result = {{"path", path}, {"view", view},
                  {"width", target->getFboWidth()},
                  {"height", target->getFboHeight()},
                  {"postActive", target->isScreenPostActive()},
                  {"postShader", target->getScreenPostShader() != nullptr},
                  {"postTexture", target->getFboTexture()}};
        return true;
    }

    if (command.tool == "kemena_delete_object")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }

        manager->selectedObjects.clear();
        manager->selectObject(uuid, true);
        manager->selectedObject = object;
        manager->deleteSelectedObjects();

        result = {{"uuid", uuid}, {"deleted", true}};
        return true;
    }

    if (command.tool == "kemena_duplicate_object")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }

        manager->selectedObjects.clear();
        manager->selectObject(uuid, true);
        manager->selectedObject = object;
        manager->duplicateSelectedObjects();

        nlohmann::json created = nlohmann::json::array();
        for (const auto &newUuid : manager->selectedObjects)
            created.push_back(newUuid);
        result = {{"sourceUuid", uuid}, {"count", created.size()}, {"uuids", created}};
        return true;
    }

    if (command.tool == "kemena_rename_object")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        const std::string name = command.arguments.value("name", "");
        if (name.empty())
        {
            error = "Missing required argument 'name'.";
            return false;
        }
        object->setName(name);
        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();
        result = {{"object", objectJson(object)}};
        return true;
    }

    if (command.tool == "kemena_set_object_transform")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }

        bool changed = false;
        if (command.arguments.contains("position"))
        {
            kVec3 position;
            if (!readVec3(command.arguments["position"], position))
            {
                error = "Invalid 'position' (expected [x, y, z]).";
                return false;
            }
            object->setPositionForced(position);
            changed = true;
        }
        if (command.arguments.contains("rotationEuler"))
        {
            kVec3 rotation;
            if (!readVec3(command.arguments["rotationEuler"], rotation))
            {
                error = "Invalid 'rotationEuler' (expected [x, y, z] in degrees).";
                return false;
            }
            object->setRotationForced(kQuat(glm::radians(rotation)));
            changed = true;
        }
        if (command.arguments.contains("scale"))
        {
            kVec3 scale;
            if (!readVec3(command.arguments["scale"], scale))
            {
                error = "Invalid 'scale' (expected [x, y, z]).";
                return false;
            }
            object->setScaleForced(scale);
            changed = true;
        }
        if (!changed)
        {
            error = "Provide at least one of 'position', 'rotationEuler' or 'scale'.";
            return false;
        }

        manager->projectSaved = false;
        manager->refreshWindowTitle();
        result = {{"object", objectJson(object)}};
        return true;
    }

    if (command.tool == "kemena_get_object")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        result = objectJson(object);
        result["templateUuid"] = object->getTemplateUuid();
        if (kObject *instanceRoot = manager->findPrefabInstanceRoot(object))
        {
            result["prefabInstanceRootUuid"] = instanceRoot->getUuid();
            result["isPrefabInstanceRoot"] = (instanceRoot == object);
            result["prefabDirty"] = manager->isPrefabDirty(instanceRoot);
        }
        return true;
    }

    if (command.tool == "kemena_apply_prefab" || command.tool == "kemena_revert_prefab")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const bool apply = (command.tool == "kemena_apply_prefab");
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = nullptr;
        if (!uuid.empty())
            object = manager->findObjectByUuid(uuid);
        else
            object = manager->getActiveSelectedObject();
        if (object == nullptr)
        {
            error = "Select an object inside a prefab instance (or pass uuid).";
            return false;
        }
        kObject *instanceRoot = manager->findPrefabInstanceRoot(object);
        if (instanceRoot == nullptr)
        {
            error = "The object is not part of a prefab instance.";
            return false;
        }

        const kString prefabRef = instanceRoot->getPrefabRef();
        const kString instanceRootUuid = instanceRoot->getUuid();
        const bool dirtyBefore = manager->isPrefabDirty(instanceRoot);
        if (apply)
        {
            if (!manager->applyPrefabInstance(instanceRoot))
            {
                error = "Could not write the prefab asset.";
                return false;
            }
            manager->clearPrefabTemplateCache();
            manager->refreshAllPrefabInstances(prefabRef);
        }
        else
        {
            manager->revertPrefabInstance(instanceRoot);
            manager->clearPrefabTemplateCache();
        }
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"applied", apply},
                  {"dirtyBefore", dirtyBefore},
                  {"instanceRootUuid", instanceRootUuid},
                  {"prefabRef", prefabRef}};
        return true;
    }

    if (command.tool == "kemena_set_object_active")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        const bool active = command.arguments.value("active", true);
        object->setActive(active);
        manager->projectSaved = false;
        result = {{"uuid", uuid}, {"active", active}};
        return true;
    }

    if (command.tool == "kemena_reparent_object")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        const std::string parentUuid = command.arguments.value("parentUuid", "");
        kObject *parent = nullptr;
        if (!parentUuid.empty())
        {
            parent = manager->findObjectByUuid(parentUuid);
            if (!parent)
            {
                error = "No scene object with UUID " + parentUuid + " to parent under.";
                return false;
            }
        }

        object->setParentKeepTransform(parent);
        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"uuid", uuid}, {"parentUuid", parentUuid}};
        return true;
    }

    // =======================================================================
    // Console log reading
    // =======================================================================
    if (command.tool == "kemena_get_console_log")
    {
        if (!manager || !manager->panelConsole)
        {
            error = "The Console panel is not available.";
            return false;
        }

        const std::string levelFilter = toLowerCopy(command.arguments.value("level", ""));
        int tail = command.arguments.value("tail", 100);
        if (tail < 1)
            tail = 1;

        std::vector<nlohmann::json> matched;
        for (const auto &item : manager->panelConsole->getItems())
        {
            const std::string level = logLevelName(item.level);
            if (!levelFilter.empty() && level != levelFilter)
                continue;
            matched.push_back({{"level", level}, {"text", item.text}});
        }

        const std::size_t start = matched.size() > static_cast<std::size_t>(tail)
                                      ? matched.size() - static_cast<std::size_t>(tail)
                                      : 0;
        nlohmann::json entries = nlohmann::json::array();
        for (std::size_t i = start; i < matched.size(); ++i)
            entries.push_back(matched[i]);

        result = {{"count", entries.size()}, {"entries", entries}};
        return true;
    }

    // =======================================================================
    // Undo / redo / save
    // =======================================================================
    if (command.tool == "kemena_undo")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        if (!manager->undoRedo.canUndo())
        {
            error = "Nothing to undo.";
            return false;
        }
        manager->undoRedo.undo();
        result = {{"undone", true},
                  {"canUndo", manager->undoRedo.canUndo()},
                  {"canRedo", manager->undoRedo.canRedo()}};
        return true;
    }

    if (command.tool == "kemena_redo")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        if (!manager->undoRedo.canRedo())
        {
            error = "Nothing to redo.";
            return false;
        }
        manager->undoRedo.redo();
        result = {{"redone", true},
                  {"canUndo", manager->undoRedo.canUndo()},
                  {"canRedo", manager->undoRedo.canRedo()}};
        return true;
    }

    if (command.tool == "kemena_get_publish_settings")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        const Manager::PublishSettings &ps = manager->publishSettings;
        const char *platformKeys[4] = {"windows", "android", "macos", "linux"};
        nlohmann::json platforms = nlohmann::json::array();
        for (int i = 0; i < 4; ++i)
        {
            const Manager::PlatformPublishSettings &p = ps.platforms[i];
            platforms.push_back({{"platform", platformKeys[i]},
                                 {"enabled", p.enabled},
                                 {"gameName", p.gameName},
                                 {"title", p.title},
                                 {"width", p.width},
                                 {"height", p.height},
                                 {"fullscreen", p.fullscreen},
                                 {"outputDir", p.outputDir},
                                 {"templateDir", p.templateDir},
                                 {"iconPath", p.iconPath},
                                 {"compression", p.compression},
                                 {"packageName", p.packageName},
                                 {"versionName", p.versionName},
                                 {"versionCode", p.versionCode},
                                 {"orientation", p.orientation}});
        }
        result = {{"platforms", platforms},
                  {"includeWorlds", ps.includeWorlds},
                  {"defaultLevel", ps.defaultLevel},
                  {"selectedPlatform", manager->publishPlatform}};
        return true;
    }

    if (command.tool == "kemena_publish_game")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        const std::string platformName =
            toLowerCopy(command.arguments.value("platform", std::string("windows")));
        int idx = -1;
        if (platformName == "windows") idx = 0;
        else if (platformName == "android") idx = 1;
        else if (platformName == "macos") idx = 2;
        else if (platformName == "linux") idx = 3;
        else
        {
            error = "Unknown platform. Use windows, android, macos or linux.";
            return false;
        }

        Manager::PlatformPublishSettings &plat = manager->publishSettings.platforms[idx];
        if (command.arguments.contains("outputDir"))
            plat.outputDir = command.arguments.value("outputDir", std::string());
        if (command.arguments.contains("templateDir"))
            plat.templateDir = command.arguments.value("templateDir", std::string());
        if (command.arguments.contains("gameName"))
            plat.gameName = command.arguments.value("gameName", plat.gameName);
        if (command.arguments.contains("title"))
            plat.title = command.arguments.value("title", plat.title);
        if (command.arguments.contains("compression"))
            plat.compression = command.arguments.value("compression", plat.compression);
        if (plat.outputDir.empty())
        {
            error = "Publish directory is not set. Pass outputDir or set it in the Publish dialog.";
            return false;
        }
        if (plat.gameName.empty())
            plat.gameName = manager->projectName.empty() ? "Game" : manager->projectName;

        manager->publishPlatform = idx;
        const bool prevAllowDialogs = manager->publishAllowDialogs;
        manager->publishAllowDialogs = false;
        const bool ok = manager->publishGame(idx);
        manager->publishAllowDialogs = prevAllowDialogs;
        manager->savePublishSettings();

        result = {{"published", ok},
                  {"platform", platformName},
                  {"gameName", plat.gameName},
                  {"outputDir", plat.outputDir},
                  {"templateDir", plat.templateDir},
                  {"message", manager->lastPublishMessage}};
        if (!ok)
        {
            error = manager->lastPublishMessage.empty() ? "Publish failed." : manager->lastPublishMessage;
            return false;
        }
        return true;
    }

    if (command.tool == "kemena_save_scene")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        if (manager->worldPath.empty())
        {
            error = "The scene has no save path yet. Save it once from the editor first.";
            return false;
        }
        manager->saveWorld();
        result = {{"saved", true},
                  {"path", manager->worldPath.string()},
                  {"projectSaved", manager->projectSaved}};
        return true;
    }

    // =======================================================================
    // Cinematic editor / playback
    // =======================================================================
    if (command.tool == "kemena_cinematic_get")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        result = {
            {"filePath", panel->getFilePath()},
            {"editing", panel->isCinematicEditing()},
            {"previewPlaying", panel->isPreviewPlaying()},
            {"previewTime", panel->getPreviewTime()},
            {"document", cinematicDocJson(panel->getDocument())},
            {"runtime", cinematicRuntimeJson()}
        };
        return true;
    }

    if (command.tool == "kemena_cinematic_open")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        const std::string rawPath = command.arguments.value("path", std::string());
        if (rawPath.empty())
        {
            error = "Missing required argument 'path'.";
            return false;
        }
        fs::path filePath = rawPath;
        if (filePath.is_relative() && manager->projectOpened)
            filePath = fs::path(manager->projectPath.c_str()) / filePath;
        std::error_code ec;
        if (!fs::exists(filePath, ec))
        {
            error = "Cinematic file not found: " + filePath.string();
            return false;
        }
        panel->openFile(filePath.string());
        if (command.arguments.value("enterEdit", false) && !panel->isCinematicEditing())
            panel->setCinematicEditing(true);
        result = {
            {"filePath", panel->getFilePath()},
            {"editing", panel->isCinematicEditing()},
            {"document", cinematicDocJson(panel->getDocument())}
        };
        return true;
    }

    if (command.tool == "kemena_cinematic_new")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        panel->newDocument();
        if (command.arguments.contains("name"))
        {
            panel->getDocumentMutable().name = command.arguments.value("name", std::string());
            panel->markDirty();
        }
        result = {
            {"filePath", panel->getFilePath()},
            {"document", cinematicDocJson(panel->getDocument())}
        };
        return true;
    }

    if (command.tool == "kemena_cinematic_save")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        const std::string rawPath = command.arguments.value("path", std::string());
        bool saved = false;
        if (!rawPath.empty())
        {
            fs::path filePath = rawPath;
            if (filePath.is_relative() && manager->projectOpened)
                filePath = fs::path(manager->projectPath.c_str()) / filePath;
            if (filePath.extension() != ".cinematic")
                filePath += ".cinematic";
            saved = panel->saveTo(filePath.string());
        }
        else
        {
            if (panel->getFilePath().empty())
            {
                error = "The cinematic has no file path yet; pass 'path'.";
                return false;
            }
            panel->saveCurrent();
            saved = true;
        }
        if (!saved)
        {
            error = "Could not write the cinematic file.";
            return false;
        }
        result = {{"saved", true}, {"path", panel->getFilePath()}};
        return true;
    }

    if (command.tool == "kemena_cinematic_set")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        AnimationDoc &doc = panel->getDocumentMutable();
        bool changed = false;

        if (command.arguments.contains("name"))
        {
            doc.name = command.arguments.value("name", std::string());
            changed = true;
        }
        if (command.arguments.contains("duration"))
        {
            const float v = command.arguments.value("duration", doc.duration);
            if (v < 0.01f)
            {
                error = "'duration' must be at least 0.01 seconds.";
                return false;
            }
            doc.duration = v;
            changed = true;
        }
        if (command.arguments.contains("fps"))
        {
            const float v = command.arguments.value("fps", doc.fps);
            if (v < 1.0f)
            {
                error = "'fps' must be at least 1.";
                return false;
            }
            doc.fps = v;
            changed = true;
        }
        if (command.arguments.contains("cameraUuid"))
        {
            const std::string uuid = command.arguments.value("cameraUuid", std::string());
            std::string camName;
            if (!uuid.empty())
            {
                kObject *cam = manager->findObjectByUuid(uuid);
                if (cam == nullptr || cam->getType() != NODE_TYPE_CAMERA)
                {
                    error = "'cameraUuid' must reference a camera object.";
                    return false;
                }
                camName = cam->getName().empty() ? uuid : cam->getName();
            }
            doc.cameraUuid = uuid;
            doc.cameraName = camName;
            changed = true;
        }
        if (command.arguments.contains("transitionType"))
        {
            const std::string type = toLowerCopy(command.arguments.value("transitionType", std::string()));
            if (type != "cut" && type != "fade" && type != "blend" && type != "fade_blend")
            {
                error = "'transitionType' must be cut, fade, blend or fade_blend.";
                return false;
            }
            doc.transitionType = type;
            changed = true;
        }
        if (command.arguments.contains("transitionDuration"))
        {
            const float v = command.arguments.value("transitionDuration", doc.transitionDuration);
            if (v < 0.0f)
            {
                error = "'transitionDuration' must be >= 0.";
                return false;
            }
            doc.transitionDuration = v;
            changed = true;
        }
        if (command.arguments.contains("transitionEasing"))
        {
            doc.transitionEasing = command.arguments.value("transitionEasing", doc.transitionEasing);
            changed = true;
        }
        if (command.arguments.contains("transitionFadeColor"))
        {
            kVec3 color;
            if (!readVec3(command.arguments["transitionFadeColor"], color))
            {
                error = "Invalid 'transitionFadeColor' (expected [r, g, b]).";
                return false;
            }
            doc.transitionFadeColor = color;
            changed = true;
        }
        if (command.arguments.contains("endMode"))
        {
            const std::string mode = toLowerCopy(command.arguments.value("endMode", std::string()));
            if (mode != "pause" && mode != "return")
            {
                error = "'endMode' must be pause or return.";
                return false;
            }
            doc.endMode = mode;
            changed = true;
        }
        if (command.arguments.contains("endFade"))
        {
            const float v = command.arguments.value("endFade", doc.endFade);
            if (v < 0.0f)
            {
                error = "'endFade' must be >= 0.";
                return false;
            }
            doc.endFade = v;
            changed = true;
        }
        if (command.arguments.contains("endFadeColor"))
        {
            kVec3 color;
            if (!readVec3(command.arguments["endFadeColor"], color))
            {
                error = "Invalid 'endFadeColor' (expected [r, g, b]).";
                return false;
            }
            doc.endFadeColor = color;
            changed = true;
        }

        if (changed)
            panel->markDirty();
        result = {{"changed", changed}, {"document", cinematicDocJson(doc)}};
        return true;
    }

    if (command.tool == "kemena_cinematic_add_keyframe")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        std::string uuid = command.arguments.value("objectUuid", std::string());
        kObject *obj = nullptr;
        if (uuid.empty())
        {
            obj = manager->getActiveSelectedObject();
            if (obj)
                uuid = obj->getUuid();
        }
        else
        {
            obj = manager->findObjectByUuid(uuid);
        }
        if (uuid.empty())
        {
            error = "Pass 'objectUuid' or select a scene object.";
            return false;
        }
        if (!command.arguments.contains("property"))
        {
            error = "Missing required argument 'property'.";
            return false;
        }
        AnimTrackProperty prop;
        std::string propPath;
        {
            const std::string rawProp = command.arguments.value("property", std::string());
            if (cinematicPropertyFromName(rawProp, prop))
                propPath.clear();
            else if (!rawProp.empty())
            {
                prop = AnimTrackProperty::ObjectProperty;
                propPath = rawProp;
            }
            else
            {
                error = "'property' must be position, rotation, scale, lookat, uix, uiy, uiscale, uirotation, uiopacity, uiframe or an object/component variable path.";
                return false;
            }
        }
        const int widgetId = command.arguments.value("widgetId", -1);
        if (animTrackPropertyIsUi(prop) && widgetId < 0)
        {
            error = "UI properties require 'widgetId' (the target widget id in the object's .ui layout).";
            return false;
        }
        if (!command.arguments.contains("time"))
        {
            error = "Missing required argument 'time'.";
            return false;
        }
        const float time = command.arguments.value("time", 0.0f);
        kVec3 value;
        bool valueOk = command.arguments.contains("value") &&
                       readVec3(command.arguments["value"], value);
        // UI channels are scalar: accept a plain number as value[0].
        if (!valueOk && animTrackPropertyIsUi(prop) &&
            command.arguments.contains("value") &&
            command.arguments["value"].is_number())
        {
            value = kVec3(command.arguments["value"].get<float>(), 0.0f, 0.0f);
            valueOk = true;
        }
        if (!valueOk)
        {
            error = "Invalid 'value' (expected [x, y, z], or a number for UI channels).";
            return false;
        }
        std::string name = command.arguments.value("objectName", std::string());
        if (name.empty() && obj)
            name = obj->getName().empty() ? uuid : obj->getName();
        if (name.empty())
            name = uuid;

        std::string widgetName = command.arguments.value("widgetName", std::string());
        if (animTrackPropertyIsUi(prop) && widgetName.empty())
        {
            const kString assetUuid = manager->getObjectUiAsset(uuid);
            if (!assetUuid.empty())
            {
                if (std::shared_ptr<GuiLayout> layout = manager->getGuiLayoutForAsset(assetUuid))
                {
                    if (const GuiWidget *w = layout->findWidget(widgetId))
                        widgetName = w->name;
                }
            }
        }

        AnimationDoc &doc = panel->getDocumentMutable();
        doc.addKeyframe(uuid, name, prop, time, value, widgetId, widgetName, propPath);
        if (command.arguments.contains("easing"))
        {
            const AnimEasing easing = cinematicEasingFromName(command.arguments.value("easing", std::string()));
            if (AnimTrack *track = doc.findTrack(uuid, prop, widgetId, propPath))
            {
                for (auto &kf : track->keyframes)
                {
                    if (std::abs(kf.time - time) < 0.001f)
                    {
                        kf.easing = easing;
                        break;
                    }
                }
            }
        }
        panel->markDirty();
        result = {
            {"objectUuid", uuid},
            {"objectName", name},
            {"property", propPath.empty() ? std::string(cinematicPropertyName(prop)) : propPath},
            {"time", time},
            {"value", nlohmann::json::array({value.x, value.y, value.z})}
        };
        if (animTrackPropertyIsUi(prop))
        {
            result["widgetId"] = widgetId;
            result["widgetName"] = widgetName;
        }
        return true;
    }

    if (command.tool == "kemena_cinematic_remove_keyframe")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        std::string uuid = command.arguments.value("objectUuid", std::string());
        if (uuid.empty())
        {
            if (kObject *sel = manager->getActiveSelectedObject())
                uuid = sel->getUuid();
        }
        if (uuid.empty())
        {
            error = "Pass 'objectUuid' or select a scene object.";
            return false;
        }
        AnimTrackProperty prop;
        std::string propPath;
        {
            const std::string rawProp = command.arguments.contains("property")
                                      ? command.arguments.value("property", std::string())
                                      : std::string();
            if (cinematicPropertyFromName(rawProp, prop))
                propPath.clear();
            else if (!rawProp.empty())
            {
                prop = AnimTrackProperty::ObjectProperty;
                propPath = rawProp;
            }
            else
            {
                error = "'property' must be position, rotation, scale, lookat, uix, uiy, uiscale, uirotation, uiopacity, uiframe or an object/component variable path.";
                return false;
            }
        }
        const int widgetId = command.arguments.value("widgetId", -1);
        if (animTrackPropertyIsUi(prop) && widgetId < 0)
        {
            error = "UI properties require 'widgetId'.";
            return false;
        }
        if (!command.arguments.contains("time"))
        {
            error = "Missing required argument 'time'.";
            return false;
        }
        const float time = command.arguments.value("time", 0.0f);
        AnimationDoc &doc = panel->getDocumentMutable();
        AnimTrack *track = doc.findTrack(uuid, prop, widgetId, propPath);
        if (track == nullptr)
        {
            error = "Track not found.";
            return false;
        }
        bool removed = false;
        for (auto it = track->keyframes.begin(); it != track->keyframes.end(); ++it)
        {
            if (std::abs(it->time - time) < 0.005f)
            {
                track->keyframes.erase(it);
                removed = true;
                break;
            }
        }
        if (!removed)
        {
            error = "No keyframe near that time.";
            return false;
        }
        panel->markDirty();
        result = {{"removed", true}, {"objectUuid", uuid},
                  {"property", propPath.empty() ? std::string(cinematicPropertyName(prop)) : propPath},
                  {"time", time}};
        return true;
    }

    if (command.tool == "kemena_cinematic_remove_track")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("objectUuid", std::string());
        AnimTrackProperty prop;
        std::string propPath;
        if (uuid.empty() || !command.arguments.contains("property"))
        {
            error = "Provide 'objectUuid' and a valid 'property'.";
            return false;
        }
        {
            const std::string rawProp = command.arguments.value("property", std::string());
            if (cinematicPropertyFromName(rawProp, prop))
                propPath.clear();
            else if (!rawProp.empty())
            {
                prop = AnimTrackProperty::ObjectProperty;
                propPath = rawProp;
            }
            else
            {
                error = "Provide 'objectUuid' and a valid 'property'.";
                return false;
            }
        }
        const int widgetId = command.arguments.value("widgetId", -1);
        if (animTrackPropertyIsUi(prop) && widgetId < 0)
        {
            error = "UI properties require 'widgetId'.";
            return false;
        }
        AnimationDoc &doc = panel->getDocumentMutable();
        bool removed = false;
        for (auto it = doc.tracks.begin(); it != doc.tracks.end(); ++it)
        {
            if (it->objectUuid == uuid && it->property == prop && it->widgetId == widgetId &&
                (prop != AnimTrackProperty::ObjectProperty || it->propertyPath == propPath))
            {
                doc.tracks.erase(it);
                removed = true;
                break;
            }
        }
        if (!removed)
        {
            error = "Track not found.";
            return false;
        }
        panel->markDirty();
        result = {{"removed", true}, {"objectUuid", uuid},
                  {"property", propPath.empty() ? std::string(cinematicPropertyName(prop)) : propPath}};
        return true;
    }

    if (command.tool == "kemena_cinematic_add_event")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        const std::string functionName = command.arguments.value("functionName", std::string());
        if (functionName.empty())
        {
            error = "Missing required argument 'functionName'.";
            return false;
        }
        const float time = command.arguments.value("time", 0.0f);
        const std::string uuid = command.arguments.value("objectUuid", std::string());
        std::string objName;
        if (!uuid.empty())
        {
            kObject *target = manager->findObjectByUuid(uuid);
            if (target == nullptr)
            {
                error = "Target object not found.";
                return false;
            }
            objName = target->getName().empty() ? uuid : target->getName();
        }
        std::string params;
        if (command.arguments.contains("params"))
        {
            if (command.arguments["params"].is_string())
                params = command.arguments["params"].get<std::string>();
            else
                params = command.arguments["params"].dump();
        }
        AnimationDoc &doc = panel->getDocumentMutable();
        AnimEventKeyframe ev;
        ev.time = time;
        ev.functionName = functionName;
        ev.params = params;
        ev.objectUuid = uuid;
        ev.objectName = objName;

        bool replaced = false;
        for (auto &existing : doc.events)
        {
            if (std::abs(existing.time - time) < 0.001f &&
                existing.functionName == functionName &&
                existing.objectUuid == uuid)
            {
                existing.params = params;
                existing.objectName = objName;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            doc.events.push_back(ev);
        std::stable_sort(doc.events.begin(), doc.events.end(),
            [](const AnimEventKeyframe &a, const AnimEventKeyframe &b) { return a.time < b.time; });
        panel->markDirty();
        result = {
            {"added", true},
            {"time", time},
            {"functionName", functionName},
            {"objectUuid", uuid},
            {"objectName", objName},
            {"params", params}
        };
        return true;
    }

    if (command.tool == "kemena_cinematic_remove_event")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        AnimationDoc &doc = panel->getDocumentMutable();
        bool removed = false;
        if (command.arguments.contains("index"))
        {
            const int index = command.arguments.value("index", -1);
            if (index >= 0 && index < (int)doc.events.size())
            {
                doc.events.erase(doc.events.begin() + index);
                removed = true;
            }
        }
        else
        {
            const float time = command.arguments.value("time", -1.0f);
            const std::string functionName = command.arguments.value("functionName", std::string());
            for (auto it = doc.events.begin(); it != doc.events.end(); ++it)
            {
                if (std::abs(it->time - time) < 0.005f &&
                    (functionName.empty() || it->functionName == functionName))
                {
                    doc.events.erase(it);
                    removed = true;
                    break;
                }
            }
        }
        if (!removed)
        {
            error = "Event not found.";
            return false;
        }
        panel->markDirty();
        result = {{"removed", true}, {"eventCount", (int)doc.events.size()}};
        return true;
    }

    if (command.tool == "kemena_cinematic_play")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "Open a project before playing a cinematic.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        PanelGame *game = manager->panelGame;
        if (panel == nullptr || game == nullptr)
        {
            error = "The Cinematic and Game panels are not available.";
            return false;
        }
        std::string path = command.arguments.value("path", std::string());
        bool saved = false;
        if (path.empty())
        {
            path = panel->getFilePath();
            if (path.empty())
            {
                error = "The cinematic has no file path yet; save it or pass 'path'.";
                return false;
            }
            if (panel->getDocument().dirty)
            {
                panel->saveCurrent();
                saved = true;
            }
        }
        else
        {
            fs::path filePath = path;
            if (filePath.is_relative())
                filePath = fs::path(manager->projectPath.c_str()) / filePath;
            std::error_code ec;
            if (!fs::exists(filePath, ec))
            {
                error = "Cinematic file not found: " + filePath.string();
                return false;
            }
            path = filePath.string();
        }

        if (panel->isCinematicEditing())
            panel->setCinematicEditing(false);
        if (game->getPlayState() == GamePlayState::Stopped)
            game->pressPlay();

        kWorld *world = manager->getWorld();
        const bool started = playCinematicFile(world, path);
        if (!started)
        {
            error = "Failed to start the cinematic: " + path;
            return false;
        }
        result = {
            {"started", true},
            {"path", path},
            {"saved", saved},
            {"playState", playStateName(game->getPlayState())},
            {"runtime", cinematicRuntimeJson()}
        };
        return true;
    }

    if (command.tool == "kemena_cinematic_control")
    {
        if (!manager || !manager->panelGame)
        {
            error = "The Game panel is not available.";
            return false;
        }
        const std::string action = toLowerCopy(command.arguments.value("action", "status"));
        if (action == "pause")
        {
            pauseCinematicPlayback(true);
        }
        else if (action == "resume")
        {
            pauseCinematicPlayback(false);
        }
        else if (action == "stop")
        {
            stopCinematicPlayback();
        }
        else if (action == "seek")
        {
            if (!command.arguments.contains("time"))
            {
                error = "Missing 'time' for seek.";
                return false;
            }
            seekCinematicPlayback(command.arguments.value("time", 0.0f));
        }
        else if (action == "set_speed")
        {
            if (!command.arguments.contains("speed"))
            {
                error = "Missing 'speed'.";
                return false;
            }
            setCinematicPlaybackSpeed(command.arguments.value("speed", 1.0f));
        }
        else if (action == "set_end_mode")
        {
            int mode = 0;
            if (command.arguments.contains("mode"))
            {
                if (command.arguments["mode"].is_number())
                    mode = command.arguments.value("mode", 0);
                else
                {
                    const std::string m = toLowerCopy(command.arguments.value("mode", std::string("pause")));
                    if (m == "return") mode = 1;
                    else if (m == "pause" || m == "hold") mode = 0;
                    else
                    {
                        error = "'mode' must be pause or return.";
                        return false;
                    }
                }
            }
            setCinematicPlaybackEndMode(mode);
        }
        else if (action != "status")
        {
            error = "Unknown cinematic action '" + action +
                    "'. Expected pause, resume, stop, seek, set_speed, set_end_mode or status.";
            return false;
        }
        result = {{"action", action}, {"runtime", cinematicRuntimeJson()}};
        return true;
    }

    if (command.tool == "kemena_cinematic_preview")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelAnimation *panel = manager->panelAnimation;
        if (panel == nullptr)
        {
            error = "The Cinematic panel is not available.";
            return false;
        }
        const std::string action = toLowerCopy(command.arguments.value("action", "status"));
        const bool gameRunning = manager->panelGame &&
                                 manager->panelGame->getPlayState() != GamePlayState::Stopped;
        if (action == "enable")
        {
            if (gameRunning)
            {
                error = "Stop game play before entering isolated cinematic preview.";
                return false;
            }
            showPanel.animationEditor = true;
            panel->setCinematicEditing(true);
        }
        else if (action == "disable")
        {
            panel->setPreviewPlaying(false);
            panel->setCinematicEditing(false);
        }
        else if (action == "play")
        {
            if (gameRunning)
            {
                error = "Stop game play before previewing a cinematic.";
                return false;
            }
            showPanel.animationEditor = true;
            panel->setPreviewPlaying(true);
        }
        else if (action == "pause")
        {
            panel->setPreviewPlaying(false);
        }
        else if (action == "stop")
        {
            panel->setPreviewPlaying(false);
            panel->setPreviewTime(0.0f);
        }
        else if (action == "seek")
        {
            if (!command.arguments.contains("time"))
            {
                error = "Missing 'time' for seek.";
                return false;
            }
            showPanel.animationEditor = true;
            panel->setPreviewTime(command.arguments.value("time", 0.0f));
        }
        else if (action != "status")
        {
            error = "Unknown preview action '" + action +
                    "'. Expected enable, disable, play, pause, stop, seek or status.";
            return false;
        }
        result = {
            {"editing", panel->isCinematicEditing()},
            {"previewPlaying", panel->isPreviewPlaying()},
            {"previewTime", panel->getPreviewTime()},
            {"filePath", panel->getFilePath()}
        };
        return true;
    }

    // =======================================================================
    // Particle editor / preview
    // =======================================================================
    if (command.tool == "kemena_particle_get")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        result = particleDocSummary(panel, manager);
        return true;
    }

    if (command.tool == "kemena_particle_open")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "Open a project before opening a particle asset.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        const std::string rawPath = command.arguments.value("path", std::string());
        if (rawPath.empty())
        {
            error = "Missing required argument 'path'.";
            return false;
        }
        fs::path filePath = rawPath;
        if (filePath.is_relative())
            filePath = fs::path(manager->projectPath.c_str()) / filePath;
        std::error_code ec;
        if (!fs::exists(filePath, ec))
        {
            error = "Particle file not found: " + filePath.string();
            return false;
        }
        panel->openFile(filePath.string());
        const bool preview = command.arguments.value("preview", true);
        if (preview)
        {
            showPanel.particleEditor = true;
            manager->setParticlePreviewEnabled(true);
            manager->updateParticlePreview(0.0f);
        }
        result = particleDocSummary(panel, manager);
        return true;
    }

    if (command.tool == "kemena_particle_new")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        panel->newDocument();
        if (command.arguments.contains("name"))
        {
            panel->getDocumentMutable().name = command.arguments.value("name", std::string());
            panel->markDirty();
        }
        if (manager->particlePreviewActive)
        {
            manager->updateParticlePreview(0.0f);
        }
        result = particleDocSummary(panel, manager);
        return true;
    }

    if (command.tool == "kemena_particle_save")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        const std::string rawPath = command.arguments.value("path", std::string());
        bool saved = false;
        if (!rawPath.empty())
        {
            fs::path filePath = rawPath;
            if (filePath.is_relative() && manager->projectOpened)
                filePath = fs::path(manager->projectPath.c_str()) / filePath;
            if (filePath.extension() != ".particle")
                filePath += ".particle";
            saved = panel->saveTo(filePath.string());
        }
        else
        {
            if (panel->getFilePath().empty())
            {
                error = "The particle document has no file path yet; pass 'path'.";
                return false;
            }
            panel->saveCurrent();
            saved = true;
        }
        if (!saved)
        {
            error = "Could not write the particle file.";
            return false;
        }
        result = {{"saved", true}, {"path", panel->getFilePath()}};
        return true;
    }

    if (command.tool == "kemena_particle_set")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        ParticleDoc &doc = panel->getDocumentMutable();
        bool changed = false;
        try
        {
            if (command.arguments.contains("name"))
            {
                doc.name = command.arguments.value("name", std::string());
                changed = true;
            }
            if (command.arguments.contains("duration"))
            {
                const float v = command.arguments.value("duration", doc.duration);
                if (v < 0.01f)
                {
                    error = "'duration' must be at least 0.01 seconds.";
                    return false;
                }
                doc.duration = v;
                changed = true;
            }
            if (command.arguments.contains("looping"))
            {
                doc.looping = command.arguments.value("looping", true);
                changed = true;
            }
            if (command.arguments.contains("emitterIndex") || command.arguments.contains("fields"))
            {
                const int idx = command.arguments.value("emitterIndex", -1);
                if (idx < 0 || idx >= (int)doc.emitters.size())
                {
                    error = "'emitterIndex' is out of range.";
                    return false;
                }
                if (command.arguments.contains("fields"))
                {
                    std::string fieldError;
                    if (!applyParticleEmitterFields(doc.emitters[idx], command.arguments["fields"], fieldError))
                    {
                        error = fieldError;
                        return false;
                    }
                    changed = true;
                }
            }
        }
        catch (const std::exception &ex)
        {
            error = std::string("Invalid particle fields: ") + ex.what();
            return false;
        }
        if (changed)
            panel->markDirty();
        if (manager->particlePreviewActive)
            manager->updateParticlePreview(0.0f);
        result = particleDocSummary(panel, manager);
        return true;
    }

    if (command.tool == "kemena_particle_add_emitter")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        const std::string name = command.arguments.value("name", std::string());
        const int index = panel->addEmitterPublic(name);
        if (index < 0)
        {
            error = "Could not add an emitter.";
            return false;
        }
        if (command.arguments.contains("fields"))
        {
            try
            {
                std::string fieldError;
                if (!applyParticleEmitterFields(panel->getDocumentMutable().emitters[index],
                                                command.arguments["fields"], fieldError))
                {
                    error = fieldError;
                    return false;
                }
                panel->markDirty();
            }
            catch (const std::exception &ex)
            {
                error = std::string("Invalid particle fields: ") + ex.what();
                return false;
            }
        }
        if (manager->particlePreviewActive)
            manager->updateParticlePreview(0.0f);
        result = particleDocSummary(panel, manager);
        result["index"] = index;
        return true;
    }

    if (command.tool == "kemena_particle_remove_emitter")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        const int index = command.arguments.value("index", -1);
        if (!panel->removeEmitterPublic(index))
        {
            error = "Invalid emitter index.";
            return false;
        }
        if (manager->particlePreviewActive)
            manager->updateParticlePreview(0.0f);
        result = particleDocSummary(panel, manager);
        return true;
    }

    if (command.tool == "kemena_particle_preview")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        const std::string action = toLowerCopy(command.arguments.value("action", std::string("status")));
        if (action == "show" || action == "play")
        {
            showPanel.particleEditor = true;
            if (!manager->particlePreviewActive)
                manager->setParticlePreviewEnabled(true);
            manager->updateParticlePreview(0.0f);
            if (action == "play")
                panel->setPreviewPlaying(true);
        }
        else if (action == "stop")
        {
            panel->setPreviewPlaying(false);
        }
        else if (action == "restart")
        {
            manager->restartParticlePreview();
        }
        else if (action != "status")
        {
            error = "Unknown particle preview action '" + action +
                    "'. Expected show, play, stop, restart or status.";
            return false;
        }
        result = particleDocSummary(panel, manager);
        return true;
    }

    if (command.tool == "kemena_particle_attach")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        PanelParticle *panel = manager->panelParticle;
        if (panel == nullptr)
        {
            error = "The Particle Editor panel is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", std::string());
        kObject *object = nullptr;
        if (!uuid.empty())
        {
            object = manager->findObjectByUuid(uuid);
            if (object == nullptr)
            {
                error = "No scene object with UUID " + uuid + ".";
                return false;
            }
        }
        else
        {
            object = manager->getActiveSelectedObject();
        }
        if (object == nullptr)
        {
            error = "Select a scene object (or pass uuid) to attach the particle system to.";
            return false;
        }
        const kString particleAssetUuid = manager->findAssetUuidByFilePath(panel->getFilePath());
        if (!particleAssetUuid.empty())
            manager->setObjectParticleAsset(object->getUuid(), particleAssetUuid);
        std::vector<kParticle> emitters = panel->buildRuntimeEmitters();
        auto &particles = object->getParticles();
        particles.clear();
        for (kParticle &p : emitters)
        {
            if (!particleAssetUuid.empty())
                p.uuid = object->getUuid() + "_" + p.uuid;
            object->addParticle(p);
        }
        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();
        result = {{"attached", true},
                  {"objectUuid", object->getUuid()},
                  {"objectName", object->getName()},
                  {"emitterCount", (int)emitters.size()}};
        return true;
    }

    // =======================================================================
    // Static lighting / probe groups
    // =======================================================================
    if (command.tool == "kemena_close_prefab")
    {
        if (!manager || !manager->prefabEditing)
        {
            error = "No prefab is being edited.";
            return false;
        }
        const bool save = command.arguments.value("save", true);
        manager->closePrefabEditor(save);
        result = {{"prefabEditing", manager->prefabEditing},
                  {"hierarchyShowsPrefab", manager->hierarchyShowsPrefab},
                  {"saved", save}};
        return true;
    }

    if (command.tool == "kemena_lighting_info")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        manager->ensureLightingSettingsLoaded();
        result = lightingInfoJson(manager);
        return true;
    }

    if (command.tool == "kemena_set_lighting_settings")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        manager->ensureLightingSettingsLoaded();
        LightingBakeSettings &s = manager->lightingSettings;
        bool changed = false;
        if (command.arguments.contains("lightmapResolution"))
        {
            const int requested = std::clamp(command.arguments.value("lightmapResolution", 128), 32, 4096);
            int snapped = 32;
            while (snapped < requested && snapped < 4096)
                snapped <<= 1;
            if (requested > 32 && (snapped - requested) > (requested - (snapped >> 1)))
                snapped >>= 1;
            s.lightmapResolution = snapped;
            changed = true;
        }
        if (command.arguments.contains("lightmapSamples"))
        {
            s.lightmapSamples = std::clamp(command.arguments.value("lightmapSamples", 8), 1, 64);
            changed = true;
        }
        if (command.arguments.contains("lightBounces"))
        {
            s.lightBounces = std::clamp(command.arguments.value("lightBounces", 2), 1, 64);
            changed = true;
        }
        if (command.arguments.contains("lightmapDenoiser"))
        {
            s.lightmapDenoiser = std::clamp(command.arguments.value("lightmapDenoiser", 0), 0, 7);
            changed = true;
        }
        if (command.arguments.contains("bakeDevice"))
        {
            s.bakeDevice = std::clamp(command.arguments.value("bakeDevice", 1), 0, 1);
            changed = true;
        }
        if (command.arguments.contains("bakeLightmaps"))
        {
            s.bakeLightmaps = command.arguments.value("bakeLightmaps", true);
            changed = true;
        }
        if (command.arguments.contains("bakeLightProbes"))
        {
            s.bakeLightProbes = command.arguments.value("bakeLightProbes", true);
            changed = true;
        }
        if (command.arguments.contains("bakeReflectionProbes"))
        {
            s.bakeReflectionProbes = command.arguments.value("bakeReflectionProbes", true);
            changed = true;
        }
        if (command.arguments.contains("lightProbeSpacing"))
        {
            s.lightProbeSpacing = std::clamp(command.arguments.value("lightProbeSpacing", 2.0f), 0.1f, 100.0f);
            changed = true;
        }
        if (command.arguments.contains("lightProbeSamples"))
        {
            s.lightProbeSamples = std::clamp(command.arguments.value("lightProbeSamples", 16), 1, 128);
            changed = true;
        }
        if (command.arguments.contains("reflectionProbeSpacing"))
        {
            s.reflectionProbeSpacing = std::clamp(command.arguments.value("reflectionProbeSpacing", 4.0f), 0.1f, 100.0f);
            changed = true;
        }
        if (command.arguments.contains("reflectionProbeResolution"))
        {
            const int requested = std::clamp(
                command.arguments.value("reflectionProbeResolution", 32), 32, 4096);
            int snapped = 32;
            while (snapped < requested && snapped < 4096)
                snapped <<= 1;
            if (requested > 32 && (snapped - requested) > (requested - (snapped >> 1)))
                snapped >>= 1;
            s.reflectionProbeResolution = snapped;
            changed = true;
        }
        if (!changed)
        {
            error = "Provide at least one lighting setting.";
            return false;
        }
        manager->saveLightingSettings();
        result = lightingInfoJson(manager);
        return true;
    }

    if (command.tool == "kemena_generate_lighting")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        if (manager->worldLoading)
        {
            error = "Wait for the world to finish loading.";
            return false;
        }
        if (manager->hierarchyShowsPrefab)
        {
            error = "Exit prefab editing before generating lighting.";
            return false;
        }
        if (manager->isLightingBakeActive())
        {
            error = "A lighting bake is already running.";
            return false;
        }
        manager->ensureLightingSettingsLoaded();
        // MCP clients expect the tool call to return once the bake is done.
        manager->generateLighting(true);
        result = lightingInfoJson(manager);
        return true;
    }

    if (command.tool == "kemena_clear_lighting")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        const std::string target = toLowerCopy(command.arguments.value("target", ""));
        if (target == "lightmaps")
            manager->clearLightmaps();
        else if (target == "lightprobes" || target == "light_probes")
            manager->clearLightProbes();
        else if (target == "reflectionprobes" || target == "reflection_probes")
            manager->clearReflectionProbes();
        else
        {
            error = "Invalid target. Expected lightmaps, light_probes or reflection_probes.";
            return false;
        }
        result = lightingInfoJson(manager);
        return true;
    }

    if (command.tool == "kemena_set_object_static")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        kObject *object = manager->findObjectByUuid(uuid);
        if (!object)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        const bool isStatic = command.arguments.value("static", true);
        object->setStatic(isStatic);
        manager->projectSaved = false;
        manager->refreshWindowTitle();
        result = {{"uuid", uuid}, {"name", object->getName()}, {"isStatic", isStatic}};
        return true;
    }

    if (command.tool == "kemena_create_probe_group")
    {
        if (!manager || !manager->projectOpened)
        {
            error = "No project is open.";
            return false;
        }
        const std::string type = toLowerCopy(command.arguments.value("type", "light"));
        if (type == "light" || type == "lightprobe" || type == "light_probe")
            manager->createLightProbeGroup();
        else if (type == "reflection" || type == "reflectionprobe" || type == "reflection_probe")
            manager->createReflectionProbeGroup();
        else
        {
            error = "Invalid type. Expected light or reflection.";
            return false;
        }
        if (command.arguments.contains("probeSize"))
        {
            const float probeSize = std::clamp(
                command.arguments.value("probeSize", 2.0f), 0.05f, 1000.0f);
            if (kLightProbeGroup *group = manager->getSelectedLightProbeGroup())
                group->setProbeSize(probeSize);
            else if (kReflectionProbeGroup *group = manager->getSelectedReflectionProbeGroup())
                group->setProbeSize(probeSize);
            manager->projectSaved = false;
            manager->refreshWindowTitle();
        }
        result = lightingInfoJson(manager);
        return true;
    }

    if (command.tool == "kemena_add_probes")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        kObject *selected = manager->getActiveSelectedObject();
        kLightProbeGroup *lightGroup = dynamic_cast<kLightProbeGroup *>(selected);
        kReflectionProbeGroup *reflectionGroup = dynamic_cast<kReflectionProbeGroup *>(selected);
        if (!lightGroup && !reflectionGroup)
        {
            error = "Select a Light Probe Group or Reflection Probe Group first.";
            return false;
        }
        const std::string mode = toLowerCopy(command.arguments.value("mode", "single"));
        if (mode != "single" && mode != "auto")
        {
            error = "Invalid mode. Expected single or auto.";
            return false;
        }
        const int count = std::clamp(command.arguments.value("count", 1), 1, 64);
        kObject *group = lightGroup ? (kObject *)lightGroup : (kObject *)reflectionGroup;

        auto probeCount = [&]() -> int
        {
            int n = 0;
            for (kObject *child : group->getChildren())
            {
                if (lightGroup)
                {
                    if (dynamic_cast<kLightProbe *>(child))
                        ++n;
                }
                else if (dynamic_cast<kReflectionProbe *>(child))
                    ++n;
            }
            return n;
        };

        const int before = probeCount();
        for (int i = 0; i < count; ++i)
        {
            if (mode == "single")
            {
                if (lightGroup)
                    manager->addLightProbeToSelectedGroup();
                else
                    manager->addReflectionProbeToSelectedGroup();
            }
            else
            {
                if (lightGroup)
                    manager->autoAddLightProbesToSelectedGroup();
                else
                    manager->autoAddReflectionProbesToSelectedGroup();
            }
        }
        const int after = probeCount();
        result = lightingInfoJson(manager);
        result["probeGroupUuid"] = group->getUuid();
        result["probeGroupName"] = group->getName();
        result["mode"] = mode;
        result["added"] = after - before;
        result["probeCount"] = after;
        return true;
    }

    if (command.tool == "kemena_set_probe_influence")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string uuid = command.arguments.value("uuid", "");
        if (uuid.empty())
        {
            error = "Missing required argument 'uuid'.";
            return false;
        }
        kObject *target = manager->findObjectByUuid(uuid);
        if (!target)
        {
            error = "No scene object with UUID " + uuid + ".";
            return false;
        }
        const bool targetIsProbe =
            dynamic_cast<kLightProbe *>(target) != nullptr ||
            dynamic_cast<kReflectionProbe *>(target) != nullptr;
        const bool targetIsGroup =
            dynamic_cast<kLightProbeGroup *>(target) != nullptr ||
            dynamic_cast<kReflectionProbeGroup *>(target) != nullptr;
        if (!targetIsProbe && !targetIsGroup)
        {
            error = "The UUID must identify a Light/Reflection Probe or a probe group.";
            return false;
        }

        const bool setRadius = command.arguments.contains("radius");
        const bool setLayerMask = command.arguments.contains("layerMask") ||
                                  command.arguments.contains("layers");
        const bool setProbeSize = command.arguments.contains("probeSize");
        const bool setStaticMeshOnly = command.arguments.contains("staticMeshOnly");
        if (!setRadius && !setLayerMask && !setProbeSize && !setStaticMeshOnly)
        {
            error = "Provide at least one of radius, probeSize, staticMeshOnly, layerMask or layers.";
            return false;
        }
        float newProbeSize = 0.0f;
        if (setProbeSize)
        {
            if (!targetIsGroup)
            {
                error = "'probeSize' applies to a probe group UUID, not an individual probe.";
                return false;
            }
            newProbeSize = std::clamp(
                command.arguments.value("probeSize", 2.0f), 0.05f, 1000.0f);
            if (kLightProbeGroup *group = dynamic_cast<kLightProbeGroup *>(target))
                group->setProbeSize(newProbeSize);
            else if (kReflectionProbeGroup *group = dynamic_cast<kReflectionProbeGroup *>(target))
                group->setProbeSize(newProbeSize);
        }
        bool newStaticMeshOnly = true;
        if (setStaticMeshOnly)
        {
            kReflectionProbeGroup *reflectionTarget =
                dynamic_cast<kReflectionProbeGroup *>(target);
            if (!reflectionTarget)
            {
                error = "'staticMeshOnly' applies to a reflection probe group UUID.";
                return false;
            }
            newStaticMeshOnly = command.arguments.value("staticMeshOnly", true);
            reflectionTarget->setStaticMeshOnly(newStaticMeshOnly);
        }

        float radius = 0.0f;
        if (setRadius)
            radius = std::max(0.0f, command.arguments.value("radius", 0.0f));

        uint32_t layerMask = 0xFFFFFFFFu;
        if (command.arguments.contains("layers"))
        {
            const auto &layerArray = command.arguments["layers"];
            if (!layerArray.is_array())
            {
                error = "'layers' must be an array of layer names.";
                return false;
            }
            layerMask = 0u;
            for (const auto &entry : layerArray)
            {
                if (!entry.is_string())
                {
                    error = "'layers' must contain only layer-name strings.";
                    return false;
                }
                const std::string layerName = entry.get<std::string>();
                int layerIndex = -1;
                for (size_t i = 0; i < manager->layerSettings.layers.size() && i < 32; ++i)
                {
                    if (manager->layerSettings.layers[i] == layerName)
                    {
                        layerIndex = (int)i;
                        break;
                    }
                }
                if (layerIndex < 0)
                {
                    error = "Unknown layer '" + layerName + "'.";
                    return false;
                }
                layerMask |= (1u << layerIndex);
            }
        }
        else if (command.arguments.contains("layerMask"))
        {
            layerMask = command.arguments.value("layerMask", 0xFFFFFFFFu);
        }

        std::vector<kObject *> probes;
        if (targetIsProbe)
        {
            probes.push_back(target);
        }
        else
        {
            std::function<void(kObject *)> collect = [&](kObject *node)
            {
                if (!node)
                    return;
                if (dynamic_cast<kLightProbe *>(node) != nullptr ||
                    dynamic_cast<kReflectionProbe *>(node) != nullptr)
                    probes.push_back(node);
                for (kObject *child : node->getChildren())
                    collect(child);
            };
            for (kObject *child : target->getChildren())
                collect(child);
        }
        if (probes.empty())
        {
            if (setRadius || setLayerMask)
            {
                error = "No probes were found under that group.";
                return false;
            }
            manager->projectSaved = false;
            manager->refreshWindowTitle();
            result = {{"updated", 0}, {"probes", nlohmann::json::array()}};
            if (setProbeSize)
                result["probeSize"] = newProbeSize;
            if (setStaticMeshOnly)
                result["staticMeshOnly"] = newStaticMeshOnly;
            return true;
        }

        nlohmann::json updated = nlohmann::json::array();
        for (kObject *probeObject : probes)
        {
            if (kLightProbe *lightProbe = dynamic_cast<kLightProbe *>(probeObject))
            {
                if (setRadius)
                    lightProbe->setInfluenceRadius(radius);
                if (setLayerMask)
                    lightProbe->setAffectLayerMask(layerMask);
                updated.push_back({
                    {"uuid", lightProbe->getUuid()},
                    {"name", lightProbe->getName()},
                    {"type", "light_probe"},
                    {"radius", lightProbe->getInfluenceRadius()},
                    {"affectLayerMask", lightProbe->getAffectLayerMask()}});
            }
            else if (kReflectionProbe *reflectionProbe = dynamic_cast<kReflectionProbe *>(probeObject))
            {
                if (setRadius)
                    reflectionProbe->setInfluenceRadius(radius);
                if (setLayerMask)
                    reflectionProbe->setAffectLayerMask(layerMask);
                updated.push_back({
                    {"uuid", reflectionProbe->getUuid()},
                    {"name", reflectionProbe->getName()},
                    {"type", "reflection_probe"},
                    {"radius", reflectionProbe->getInfluenceRadius()},
                    {"affectLayerMask", reflectionProbe->getAffectLayerMask()}});
            }
        }

        manager->projectSaved = false;
        manager->refreshWindowTitle();
        result = {{"updated", updated.size()}, {"probes", updated}};
        if (setProbeSize)
            result["probeSize"] = newProbeSize;
        if (setStaticMeshOnly)
            result["staticMeshOnly"] = newStaticMeshOnly;
        return true;
    }

    // =======================================================================
    // Asset listing
    // =======================================================================
    if (command.tool == "kemena_list_assets")
    {
        if (!manager)
        {
            error = "Editor is not available.";
            return false;
        }
        const std::string typeFilter = toLowerCopy(command.arguments.value("type", ""));

        std::vector<nlohmann::json> assets;
        for (const auto &entry : manager->fileMap)
        {
            if (!typeFilter.empty() && toLowerCopy(entry.second.type) != typeFilter)
                continue;
            assets.push_back({{"uuid", entry.first},
                              {"path", entry.second.path},
                              {"type", entry.second.type}});
        }
        std::sort(assets.begin(), assets.end(),
                  [](const nlohmann::json &a, const nlohmann::json &b)
                  { return a.value("path", std::string()) < b.value("path", std::string()); });

        nlohmann::json list = nlohmann::json::array();
        for (const auto &asset : assets)
            list.push_back(asset);

        result = {{"count", list.size()}, {"assets", list}};
        return true;
    }

    error = "Unsupported tool: " + command.tool;
    return false;
}

void PanelMcp::draw(bool &opened)
{
    focused = false;
    if (!opened)
        return;

    gui->windowStart("MCP Server", &opened);
    focused = gui->isWindowFocused();

    const McpServerState state = server.getState();
    const bool running = server.isRunning();
    const bool busy = state == McpServerState::Starting;
    const std::string displayUrl = previewUrl(host, port, endpoint);

    // ---- Status ----
    gui->textColored(statusColor(state), "Status: " + server.getStateString());
    gui->sameLine();
    gui->textDisabled("Requests: " + std::to_string(server.getRequestCount()));

    if (state == McpServerState::Error && !server.getLastError().empty())
        gui->textColored(statusColor(McpServerState::Error), server.getLastError());

    gui->textWrapped(
        "Exposes the editor to MCP clients over Streamable HTTP. Point an MCP "
        "client at the URL below; tool calls run on the editor's main thread.");

    gui->separatorText("Connection");

    gui->beginDisabled(running || busy);
    gui->inputText("Host", host, 64);
    gui->inputInt("Port", &port, 1, 100);
    if (port < 1)
        port = 1;
    else if (port > 65535)
        port = 65535;
    gui->inputText("Endpoint", endpoint, 64);
    gui->inputText("Server Name", serverName, 128);
    gui->inputText("Server Version", serverVersion, 32);
    gui->endDisabled();

    gui->labelText("URL", displayUrl);
    gui->sameLine();
    if (gui->smallButton("Copy URL"))
    {
        gui->setClipboardText(displayUrl);
        copiedExpiry = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    }
    if (std::chrono::steady_clock::now() < copiedExpiry)
    {
        gui->sameLine();
        gui->textDisabled("Copied!");
    }

    gui->separatorText("Authentication");
    gui->beginDisabled(running || busy);
    gui->checkbox("Require Bearer Token", &authEnabled);
    if (authEnabled)
    {
        gui->inputTextWithHint("Token", "shared secret", authToken, 256,
                               ImGuiInputTextFlags_Password);
        if (authToken.empty())
            gui->textColored(statusColor(McpServerState::Starting),
                             "Set a token or authentication stays disabled.");
    }
    gui->endDisabled();

    gui->separatorText("Control");
    gui->beginDisabled(busy);
    if (running)
    {
        if (gui->button("Stop Server", kIvec2(140, 0)))
            server.stop();
    }
    else if (gui->button("Start Server", kIvec2(140, 0)))
    {
        saveConfig();
        if (!server.start(currentConfig()) && manager && manager->panelConsole)
            manager->panelConsole->addLog(LogLevel::Error, "[MCP] %s",
                                          server.getLastError().c_str());
        // Publish a snapshot immediately so a client that connects before the
        // next frame still gets meaningful status data.
        server.setStatusSnapshot(buildSnapshot());
    }
    gui->endDisabled();

    gui->sameLine();
    gui->beginDisabled(running || busy);
    if (gui->button("Save Settings"))
        saveConfig();
    gui->sameLine();
    if (gui->button("Reload"))
        loadConfig();
    gui->endDisabled();

    if (!configMessage.empty())
    {
        gui->textColored(configMessageIsError ? statusColor(McpServerState::Error)
                                              : statusColor(McpServerState::Running),
                         configMessage);
    }

    // ---- Tool list ----
    const nlohmann::json tools = McpServer::buildToolList();
    gui->separatorText(("Tools (" + std::to_string(tools.size()) + ")").c_str());
    if (gui->collapsingHeader("Available MCP tools", ImGuiTreeNodeFlags_DefaultOpen))
    {
        for (const auto &tool : tools)
        {
            const std::string name = tool.value("name", "");
            const std::string title = tool.value("title", "");
            if (gui->treeStart(name + (title.empty() ? "" : "  -  " + title)))
            {
                gui->textWrapped(tool.value("description", ""));
                gui->treeEnd();
            }
        }
    }

    // ---- Activity log ----
    gui->separatorText("Activity");
    gui->checkbox("Auto-scroll", &autoScrollLog);
    gui->sameLine();
    if (gui->smallButton("Clear"))
        server.clearLog();

    const std::vector<std::string> lines = server.getLog();
    gui->childStart("##McpActivityLog", kVec2(0, 180), ImGuiChildFlags_Borders,
                    ImGuiWindowFlags_HorizontalScrollbar);
    if (lines.empty())
        gui->textDisabled("No activity yet.");
    else
        for (const auto &line : lines)
            gui->textWrapped(line);
    if (autoScrollLog)
        gui->setScrollHereY(1.0f);
    gui->childEnd();

    gui->windowEnd();
}
