"""MCP server (stdio) for the Luthien editor control channel.

Bridges Model Context Protocol tool calls to the editor's localhost JSON-RPC channel
(`Luthien.exe --control-port <port>`). Standard library only. See tools/mcp/README.md.
"""

import json
import os
import socket
import subprocess
import sys
import time

PROTOCOL_VERSION = "2025-06-18"
SUPPORTED_VERSIONS = ("2025-06-18", "2025-03-26", "2024-11-05")
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PORT = int(os.environ.get("LUTH_CONTROL_PORT", "47800"))
EDITOR = os.environ.get("LUTH_EDITOR", os.path.join(REPO, "bin", "windows-x86_64", "Debug", "Runtime", "Luthien.exe"))
CALL_TIMEOUT = float(os.environ.get("LUTH_CONTROL_TIMEOUT", "120"))


def obj(props=None, required=None):
    schema = {"type": "object", "properties": props or {}}
    if required:
        schema["required"] = required
    return schema


S = {"type": "string"}
B = {"type": "boolean"}
I = {"type": "integer"}
V3 = {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3}
ANY = {}

ADDRESS = {"type": "string", "description": "<entity>:<Component>[.<field.path>] (entity = unique name or UUID; "
                                            "Component = type name, JSON key or label), or scene:environment[.<field>]"}

# tool name -> (channel method, description, input schema)
TOOLS = {
    "ping": ("ping", "Editor version, project, scene path, dirty flag and play state.", obj()),
    "scene_info": ("scene.info", "Active scene: path, dirty flag, entity count, environment.", obj()),
    "scene_load": ("scene.load", "Open a scene (.luth path, absolute or project-relative). Refuses a dirty scene unless "
                                 "force (discard) or prompt (raise the editor's Unsaved Changes dialog instead).",
                   obj({"path": S, "force": B, "prompt": B}, ["path"])),
    "scene_save": ("scene.save", "Save the active scene to its path.", obj()),
    "scene_new": ("scene.new", "New empty scene (same force/prompt rules as scene_load).", obj({"force": B, "prompt": B})),
    "entity_list": ("entity.list", "Entities with UUID, name, parent and component names.",
                    obj({"filter": {"type": "string", "description": "name substring"}, "limit": I})),
    "entity_delete": ("entity.delete", "Delete an entity and its children (undoable).", obj({"entity": S}, ["entity"])),
    "entity_duplicate": ("entity.duplicate", "Duplicate an entity subtree (undoable).", obj({"entity": S}, ["entity"])),
    "component_schema": ("component.schema", "Registered components and fields: types, ranges, enum values, flags.",
                         obj({"component": S})),
    "property_get": ("property.get", "Read a component field, a whole component, or the scene environment.",
                     obj({"address": ADDRESS}, ["address"])),
    "property_set": ("property.set", "Write a field (or a partial component object). Undoable like an inspector edit; "
                                     "marks the scene dirty.", obj({"address": ADDRESS, "value": ANY}, ["address", "value"])),
    "camera_get": ("camera.get", "Scene viewport camera: position, target, yaw/pitch, FOV.", obj()),
    "camera_set": ("camera.set", "Place the viewport camera at position looking at target; optional FOV (deg).",
                   obj({"position": V3, "target": V3, "fov": {"type": "number"}})),
    "capture": ("capture", "Capture the scene viewport after N frames. ldr: PNG path (default temp). hdr: .pfm/.hdr path "
                           "for linear radiance in nits (exposed=true keeps pre-exposed values). Returns paths and stats.",
                obj({"ldr": S, "hdr": S, "frames": I, "exposed": B})),
    "log_read": ("log.read", "Editor log since a sequence number, filtered by level (trace..error) and channel.",
                 obj({"since": I, "level": S, "channel": S, "limit": I})),
    "validation_count": ("validation.count", "Vulkan validation errors since startup.", obj()),
    "gpu_timers": ("gpu.timers", "Per-pass GPU timings of the latest frame (2-frame latency) and frame time.", obj()),
    "vram": ("vram", "Device-local VRAM usage, OS budget and VMA-allocated bytes, in MiB.", obj()),
    "pick": ("pick", "Click-select at scene viewport pixel (x, y) like a mouse click; returns the picked selection.",
             obj({"x": I, "y": I}, ["x", "y"])),
    "shaders_reload": ("shaders.reload", "Recompile shaders whose library name matches (exact, else substring; omit for all). Returns "
                                         "reloaded/failed names and errors logged meanwhile.",
                       obj({"name": S})),
    "editor_state": ("editor.state", "Panels (open/visible/focused), open popups, selection, undo/redo stacks, scene.",
                     obj()),
    "editor_layout": ("editor.layout", "Dock layout: every top-level window (pos, size, dock node, focus) plus imgui.ini.",
                      obj()),
    "editor_quit": ("editor.quit", "Close the editor like the window X: a dirty scene raises Unsaved Changes unless force.",
                    obj({"force": B})),
    "editor_undo": ("editor.undo", "Undo the last editor command.", obj()),
    "editor_redo": ("editor.redo", "Redo.", obj()),
    "editor_select": ("editor.select", "Select entities (names/UUIDs) or an asset (path or UUID) for the inspector.",
                      obj({"entities": {"type": "array", "items": S}, "asset": S})),
    "ui_items": ("ui.items", "Labelled ImGui items drawn last frame (window, label, rect, checked/open flags).",
                 obj({"window": {"type": "string", "description": "window name substring"},
                      "filter": {"type": "string", "description": "label substring"}})),
    "ui_click": ("ui.click", "Activate a button/checkbox/menu item/tree node by label through ImGui's own activation "
                             "(no OS input). Exact label (contains=true matches a substring); index picks among duplicates. "
                             "button=right|double synthesizes ImGui mouse events at the item instead (context menus, "
                             "double-click opens).",
                 obj({"label": S, "window": S, "index": I, "contains": B,
                      "button": {"type": "string", "enum": ["left", "right", "double"]}}, ["label"])),
    "ui_panel": ("ui.panel", "Open/close/focus an editor panel by window name.", obj({"name": S, "open": B, "focus": B},
                                                                                     ["name"])),
    "ui_screenshot": ("ui.screenshot", "PNG of the whole editor window as composited (PrintWindow).",
                      obj({"path": S, "inline": B})),
}

LAUNCH_TOOL = {
    "name": "editor_launch",
    "description": "Start Luthien with the control channel on (if none answers), optionally opening a project; waits "
                   "until it responds.",
    "inputSchema": obj({"project": {"type": "string", "description": ".luthproj path or project folder"},
                        "wait_seconds": I}),
}


class Channel:
    def __init__(self):
        self.sock = None
        self.buf = b""
        self.next_id = 1

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None
        self.buf = b""

    def connect(self, timeout=2.0):
        if self.sock:
            return
        s = socket.create_connection(("127.0.0.1", PORT), timeout=timeout)
        s.settimeout(CALL_TIMEOUT)
        self.sock = s

    def send(self, data):
        # A stale socket (editor restarted) fails here, before the editor saw anything, so one retry on a fresh
        # connection is safe. Failures after the request went out are never retried: the editor may have run it.
        for attempt in range(2):
            try:
                self.connect()
                self.sock.sendall(data)
                return
            except OSError:
                self.close()
                if attempt == 1:
                    raise

    def call(self, method, params):
        rid = self.next_id
        self.next_id += 1
        msg = {"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}}
        self.send((json.dumps(msg) + "\n").encode("utf-8"))
        try:
            while True:
                while b"\n" not in self.buf:
                    chunk = self.sock.recv(1 << 16)
                    if not chunk:
                        raise ConnectionError("editor closed the connection")
                    self.buf += chunk
                line, self.buf = self.buf.split(b"\n", 1)
                reply = json.loads(line.decode("utf-8"))
                if reply.get("id") == rid:
                    return reply
                if reply.get("id") is None and "error" in reply:
                    return reply   # busy or unparsable, answered without reading our id
        except (OSError, ValueError):
            self.close()
            raise OSError("no reply (the request may still have run)")


CHANNEL = Channel()


def text_result(payload, is_error=False):
    text = payload if isinstance(payload, str) else json.dumps(payload, indent=1)
    return {"content": [{"type": "text", "text": text}], "isError": is_error}


def launch(args):
    try:
        CHANNEL.call("ping", {})
        return text_result("editor already running on port %d" % PORT)
    except OSError:
        pass
    if not os.path.exists(EDITOR):
        return text_result("editor not built: %s (set LUTH_EDITOR)" % EDITOR, True)
    cmd = [EDITOR, "--control-port", str(PORT)]
    if args.get("project"):
        cmd.append(os.path.abspath(args["project"]))
    flags = getattr(subprocess, "DETACHED_PROCESS", 0) | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
    subprocess.Popen(cmd, cwd=os.path.dirname(EDITOR), creationflags=flags,
                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    deadline = time.time() + int(args.get("wait_seconds", 90))
    while time.time() < deadline:
        time.sleep(1.0)
        try:
            reply = CHANNEL.call("ping", {})
            return text_result(reply.get("result", reply))
        except OSError:
            continue
    return text_result("editor started but did not answer on port %d" % PORT, True)


def call_tool(name, args):
    if name == "editor_launch":
        return launch(args)
    if name not in TOOLS:
        return text_result("unknown tool %s" % name, True)
    method = TOOLS[name][0]
    params = dict(args)
    inline = params.pop("inline", False)
    try:
        reply = CHANNEL.call(method, params)
    except OSError as e:
        return text_result("editor not reachable on 127.0.0.1:%d (%s); start it with editor_launch" % (PORT, e), True)
    if "error" in reply:
        return text_result(reply["error"].get("message", "error"), True)
    result = reply.get("result")
    out = text_result(result)
    if inline and isinstance(result, dict) and result.get("path", "").endswith(".png"):
        import base64
        with open(result["path"], "rb") as f:
            out["content"].append({"type": "image", "data": base64.b64encode(f.read()).decode("ascii"),
                                   "mimeType": "image/png"})
    return out


def handle(msg):
    method = msg.get("method")
    if method == "initialize":
        client = msg.get("params", {}).get("protocolVersion", PROTOCOL_VERSION)
        return {"protocolVersion": client if client in SUPPORTED_VERSIONS else PROTOCOL_VERSION, "capabilities": {"tools": {}},
                "serverInfo": {"name": "luth-editor", "version": "1.0.0"},
                "instructions": "Drives a running Luthien editor. Call editor_launch first if ping fails. LuthShot "
                                "remains the cold-start, reproducible capture gate."}
    if method == "ping":
        return {}
    if method == "tools/list":
        tools = [{"name": n, "description": d, "inputSchema": s} for n, (_, d, s) in TOOLS.items()]
        return {"tools": [LAUNCH_TOOL] + tools}
    if method == "tools/call":
        p = msg.get("params", {})
        return call_tool(p.get("name", ""), p.get("arguments") or {})
    raise KeyError(method)


def main():
    # Windows pipes default to the ANSI code page; MCP is UTF-8 JSON.
    sys.stdin.reconfigure(encoding="utf-8")
    sys.stdout.reconfigure(encoding="utf-8")
    out = sys.stdout
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        if "id" not in msg:
            continue   # notification (initialized, cancelled)
        try:
            body = {"jsonrpc": "2.0", "id": msg["id"], "result": handle(msg)}
        except KeyError as e:
            body = {"jsonrpc": "2.0", "id": msg["id"], "error": {"code": -32601, "message": "unknown method %s" % e}}
        except Exception as e:  # keep the server alive whatever one call does
            body = {"jsonrpc": "2.0", "id": msg["id"], "error": {"code": -32603, "message": str(e)}}
        out.write(json.dumps(body) + "\n")
        out.flush()


if __name__ == "__main__":
    main()
