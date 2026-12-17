# Kemena3D

Kemena3D is an open-source, cross-platform 3D game engine built with C++, powered by the underlying Kemena3D SDK rendering engine.

If you're looking for the core 3D rendering engine - Kemena3D SDK, please visit the following page instead: https://github.com/leezhieng/Kemena3D-SDK

## Website

You can find the latest release, tutorials and additional information at: https://www.kemena3d.com

## Screenshots

![Editor Screenshot](https://kemena3d.com/site/wp-content/uploads/2026/07/kemena_material.png)

![Editor Screenshot](https://kemena3d.com/site/wp-content/uploads/2026/06/kemena_mesh.png)

![Editor Screenshot](https://kemena3d.com/site/wp-content/uploads/2026/04/kemena_screenshot.png)

![Editor Screenshot](https://kemena3d.com/site/wp-content/uploads/2026/04/kemena_screenshot_asset.png)

## Scripting

Gameplay is scripted with [AngelScript](https://www.angelcode.com/angelscript/),
authored either as text `.as` files or visually in the **Script Editor** node
graph. Attach a script to any object in the Inspector; pressing **Play**
compiles scripts to bytecode (under the project's `Library/Scripts` folder) and
runs their lifecycle functions. Use **Run → Build Scripts** to compile manually.

See the SDK's [Scripting guide](https://github.com/leezhieng/Kemena3D-SDK/blob/main/Documentation/Scripting.md)
for the host API and node-graph reference.

## MCP Server

The editor can expose itself to AI agents and other
[Model Context Protocol](https://modelcontextprotocol.io) clients through a built-in
MCP server. Open **Window → General → MCP Server** to configure the listen address,
port, endpoint, server name and optional bearer-token authentication, then press
**Start Server**.

The default endpoint is `http://127.0.0.1:8765/mcp` (Streamable HTTP transport).
Settings are saved to `Config/mcp.json` inside the current project, or to
`mcp_config.json` in the editor working directory when no project is open.
The server binds to `127.0.0.1` by default; set the host to `0.0.0.0` to accept
connections from other machines, and enable **Require Bearer Token** before doing so.

Available tools:

### Editor / scene

| Tool | Purpose |
| --- | --- |
| `kemena_editor_status` | Report server/project state, scene object count and selection. |
| `kemena_list_panels` | List editor panels and their visibility. |
| `kemena_set_panel_visibility` | Show or hide an editor panel. |
| `kemena_list_scene_objects` | List every object in the active scene (UUID, name, type, parent, active). |
| `kemena_get_object` | Return an object's transform, hierarchy, tags and attached scripts. |
| `kemena_create_object` | Create an empty/mesh primitive/light/camera/audio object. |
| `kemena_instantiate_prefab` | Spawn a `.prefab` asset into the scene. |
| `kemena_create_terrain` | Create the scene's terrain tile (256 units, 513 resolution). |
| `kemena_delete_object` | Delete an object (and its children). |
| `kemena_duplicate_object` | Duplicate an object and select the duplicate. |
| `kemena_rename_object` | Rename an object. |
| `kemena_set_object_transform` | Set local position, Euler rotation (degrees) and/or scale. |
| `kemena_set_object_active` | Activate/deactivate an object. |
| `kemena_reparent_object` | Reparent an object, preserving its world transform. |
| `kemena_select_object` | Select a scene object by UUID. |
| `kemena_console_log` | Write an informational/warning/error line to the Console panel. |
| `kemena_get_console_log` | Read recent Console lines (optionally filtered by severity). |
| `kemena_undo` / `kemena_redo` | Undo or redo the last editor action. |
| `kemena_save_scene` | Save the active world/scene to disk. |
| `kemena_list_assets` | List project assets, optionally filtered by type. |
| `kemena_get_publish_settings` | Return the per-platform publish settings. |
| `kemena_publish_game` | Publish the game (windows/android/macos/linux) into a directory: writes `<game>.pak` and the platform output. |
| `kemena_apply_prefab` | Apply a prefab instance's pending edits (root or child) back to the `.prefab` asset and refresh all instances. |
| `kemena_revert_prefab` | Discard a prefab instance's pending edits and reload it from the `.prefab`. |
| `kemena_cinematic_get` | Current cinematic document, preview state and runtime playback status. |
| `kemena_cinematic_open` / `kemena_cinematic_new` / `kemena_cinematic_save` | Open, create or save a `.cinematic` document. |
| `kemena_cinematic_set` | Set cinematic duration/fps, camera, transition (cut/fade/blend/fade_blend) and end behavior (pause/return). |
| `kemena_cinematic_add_keyframe` / `kemena_cinematic_remove_keyframe` / `kemena_cinematic_remove_track` | Edit position/rotation/scale/lookat tracks. |
| `kemena_cinematic_add_event` / `kemena_cinematic_remove_event` | Add/remove script-call events (function lookup on target, parents and children). |
| `kemena_cinematic_play` / `kemena_cinematic_control` | Play a cinematic in the Game view; pause/resume/stop/seek/speed/end mode/status. |
| `kemena_cinematic_preview` | Drive the isolated Cinematic editor preview (enable/disable/play/pause/stop/seek/status). |

### AngelScript

| Tool | Purpose |
| --- | --- |
| `kemena_script_api` | Enumerate every AngelScript type, method, global function, property, enum and lifecycle event available to scripts. |
| `kemena_list_scripts` | List `.as` and `.logic` script assets with their UUIDs and attached objects. |
| `kemena_read_script` | Read a script's source. |
| `kemena_write_script` | Create or overwrite a `.as` script inside `Assets/`. |
| `kemena_compile_script` | Compile a script to bytecode and return compiler diagnostics. |
| `kemena_attach_script` | Attach a `.as`/`.logic` script to a scene object. |
| `kemena_detach_script` | Remove a script component from an object. |
| `kemena_list_object_scripts` | List the script components attached to an object. |
| `kemena_set_script_active` | Enable or disable a script component. |
| `kemena_play_mode` | Play, pause, resume, stop or query the in-editor game. |

Tools that mutate editor state are marshalled onto the main thread, so they are
safe to call while the editor is rendering. `kemena_script_api` reflects the
live `kScriptManager` engine, so it always matches the bindings actually loaded
by the running editor.

## Game Export & Asset Packaging

Kemena3D can export your project as a standalone distributable game.
The export process:

1. Compiles all scripts to bytecode
2. Saves the current world as `scene.world`
3. Stages all assets (`Library/ImportedAssets`, `Library/Shaders`, `Library/Scripts`)
4. **Packages everything into a single `<GameName>.kpak` file** with per-file LZNT1 compression
5. Copies the runtime executable and renames it to match your game name
6. Writes a `game.config` with window settings (title, resolution, fullscreen)

The `.kpak` format provides:
- **Single-file distribution** — no loose asset files
- **O(1) random access** — assets are streamed on demand without full-archive decompression
- **Automatic detection** — the runtime auto-finds the `.kpak` next to the executable

If packaging fails for any reason, the editor falls back to copying loose files into a `data/` folder (compatible with the runtime's `data/` folder detection).
