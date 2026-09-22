# Luth editor MCP server

`luth_mcp.py` exposes a running Luthien editor to MCP clients (Claude Code and others) through the editor's
control channel. It is a stdio MCP server written against the Python 3 standard library only.

```
MCP client  --stdio-->  tools/mcp/luth_mcp.py  --TCP 127.0.0.1:<port>, JSON-RPC lines-->  Luthien.exe --control-port <port>
```

LuthShot stays the cold-start, reproducible capture gate (`scripts/quality/reference.ps1`); this server is for
live iteration against a warm editor and for smoke-testing editor state.

## Register it

The repository root ships `.mcp.json`, so Claude Code started at the repo root offers the `luth-editor` server
on first use (approve it when asked, or check `/mcp`). To register it by hand instead:

```
claude mcp add luth-editor --scope project -- python tools/mcp/luth_mcp.py
```

Environment (optional): `LUTH_CONTROL_PORT` (default 47800), `LUTH_EDITOR` (default the Debug
`bin/windows-x86_64/Debug/Runtime/Luthien.exe` of this checkout), `LUTH_CONTROL_TIMEOUT` (seconds, default 120).

## Start the editor

Either call the `editor_launch` tool (starts Luthien with the flag and an optional project, then waits for it), or
start it yourself:

```
bin\windows-x86_64\Debug\Runtime\Luthien.exe --control-port 47800 path\to\Project.luthproj
```

Without `--control-port` the editor opens no socket. The channel binds 127.0.0.1 only, refuses non-loopback
peers and serves one client at a time.

## Tools

| Tool | Does |
|---|---|
| `editor_launch` | Start Luthien with the channel on (unless one answers); optional project |
| `ping`, `scene_info` | Version, project, scene path, dirty flag, play state, environment |
| `scene_load`, `scene_save`, `scene_new` | Open/save/new. A dirty scene is refused unless `force` (discard) or `prompt` (raise the editor's Unsaved Changes dialog) |
| `entity_list`, `entity_delete`, `entity_duplicate` | List entities with components; undoable delete/duplicate |
| `component_schema` | Registered components and fields: types, ranges, enum values, flags |
| `property_get`, `property_set` | Any field through the component registry: `Sun:DirectionalLight.intensity`, `Crate:Collider.box.halfExtents`, `Lamp:PointLight` (whole component), `scene:environment.sky.rotation`. Sets are undoable and mark the scene dirty |
| `camera_get`, `camera_set` | Scene viewport camera (position, target, FOV) |
| `capture` | Viewport after N frames: LDR PNG (as displayed) and/or HDR `.pfm`/`.hdr` in nits (`exposed` keeps pre-exposed values), with mean and peak stats |
| `log_read`, `validation_count`, `gpu_timers` | Log since a sequence number (level/channel filters), Vulkan validation error count, per-pass GPU ms |
| `shaders_reload` | Recompile shaders by name or substring, report failures and errors |
| `editor_state`, `editor_layout` | Panels (open/visible/focused/docked), open popups, selection, undo/redo stacks; every window's pos/size/dock node plus `imgui.ini` |
| `editor_undo`, `editor_redo`, `editor_select`, `editor_quit` | History, entity/asset selection, close like the window X |
| `ui_items`, `ui_click` | Labelled ImGui items drawn last frame (hidden `##` labels included; Project panel cells are named after their file; widgets ImGui reports no label for, like combos, are still clickable by their `##id` text, e.g. `CullMode`); activate one by label (buttons, checkboxes, menu items, tree nodes) through ImGui's own activation (exact label; `contains` for substring), or `button: right/double` for context menus and double-click opens via synthesized ImGui mouse events. No OS input either way |
| `ui_panel`, `ui_screenshot` | Open/close/focus a panel; PNG of the whole editor window |

Paths may be absolute or project-relative. Captures without a path go to `%TEMP%\luth_control\`.

## Wire protocol

One JSON-RPC 2.0 object per line in each direction, e.g.

```
{"jsonrpc":"2.0","id":1,"method":"property.set","params":{"address":"Sun:DirectionalLight.intensity","value":50000}}
{"jsonrpc":"2.0","id":1,"result":50000.0}
```

Method names are the tool names with the first `_` as `.` (`scene_load` is `scene.load`). Requests run on the
editor's main thread between frames; captures, screenshots and shader reloads reply once the render stage has
finished the frame, UI clicks two frames after activation. See `docs/development/arch/editor.md` (Control channel).
