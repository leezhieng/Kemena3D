#include "panel_mcp.h"

#include "mainmenu.h" // showPanel / pendingFocusWindow globals

#include <algorithm>
#include <cctype>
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
        {"mcp", showPanel.mcp}};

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
            editor["sceneObjectCount"] = scene->getObjects().size();
        for (const auto &uuid : manager->selectedObjects)
            editor["selectedObjects"].push_back(uuid);
    }

    snapshot["editor"] = editor;
    return snapshot;
}

void PanelMcp::update()
{
    // Keep the read-only tool snapshot in sync with the editor. The snapshot is
    // only consumed by network requests, so skip the per-frame allocation while
    // the server is stopped.
    if (server.isRunning())
        server.setStatusSnapshot(buildSnapshot());

    // Drain tool calls that need to run on the main thread.
    McpCommand command;
    while (server.pollCommand(command))
    {
        nlohmann::json result = nlohmann::json::object();
        std::string error;
        const bool ok = executeCommand(command, result, error);
        server.completeCommand(command.id, ok, result, error);
    }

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
    else
    {
        error = "Unknown panel '" + panel +
                "'. Expected one of: world, inspector, hierarchy, project, "
                "console, shaderEditor, scriptEditor, game, animatorEditor, "
                "animationEditor, particleEditor, guiEditor, mcp.";
        return false;
    }

    if (visible && focusWindow)
        pendingFocusWindow = focusWindow;
    return true;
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

        result = {{"state", playStateName(game->getPlayState())}};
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

        if (command.arguments.contains("position"))
        {
            kVec3 position;
            if (!readVec3(command.arguments["position"], position))
            {
                error = "Invalid 'position' (expected [x, y, z]).";
                return false;
            }
            object->setPositionForced(position);
        }

        if (command.arguments.contains("parentUuid"))
        {
            const std::string parentUuid = command.arguments.value("parentUuid", std::string());
            if (!parentUuid.empty())
            {
                kObject *parent = manager->findObjectByUuid(parentUuid);
                if (!parent)
                {
                    error = "No scene object with UUID " + parentUuid + " to parent under.";
                    return false;
                }
                object->setParentKeepTransform(parent);
            }
        }

        manager->projectSaved = false;
        manager->refreshWindowTitle();
        if (manager->panelHierarchy)
            manager->panelHierarchy->refreshList();

        result = {{"object", objectJson(object)}};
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
