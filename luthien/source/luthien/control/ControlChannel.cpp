#include "lepch.h"
#include "luthien/control/ControlChannel.h"
#include "luthien/control/ControlServer.h"
#include "luthien/control/UiProbe.h"
#include "luthien/Editor.h"
#include "luthien/EditorSelection.h"
#include "luthien/CommandHistory.h"
#include "luthien/PlayModeController.h"
#include "luthien/commands/ComponentEditCommand.h"
#include "luthien/commands/EntityCommands.h"
#include "luthien/panels/ScenePanel.h"

#include "luth/core/Version.h"
#include "luth/core/diagnostics/Log.h"
#include "luth/jobs/SpinLock.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include "luth/scene/systems/PickingSystem.h"
#include "luth/renderer/rendergraph/RenderGraphSnapshot.h"
#include "luth/renderer/shader/ShaderLibrary.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/Image.h"
#include "luth/scene/Components.h"
#include "luth/scene/reflection/PropertyAccess.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/tools/ScreenshotHarness.h"

#include <imgui.h>

#include <cstdlib>
#include <deque>
#include <functional>

namespace Luth::Control
{
    using json = nlohmann::json;
    namespace fs = std::filesystem;

    namespace
    {
        // ---- Wire ----

        struct Request
        {
            json id;
            u32 generation = 0;
            std::string method;
            json params;
        };

        struct Failure { int code; std::string message; };
        [[noreturn]] void Fail(std::string message, int code = -32602) { throw Failure{ code, std::move(message) }; }

        void Send(const Request& r, json body)
        {
            body["jsonrpc"] = "2.0";
            body["id"] = r.id;
            ControlServer::PushReply(body.dump(-1, ' ', false, json::error_handler_t::replace), r.generation);
        }
        void Reply(const Request& r, json result) { Send(r, { { "result", std::move(result) } }); }
        void ReplyError(const Request& r, int code, const std::string& msg)
        {
            Send(r, { { "error", { { "code", code }, { "message", msg } } } });
        }

        // Work that finishes on a later frame. `step` runs once per frame in its phase after `wait` frames and
        // returns true when it has replied.
        enum class Phase { Editor, Rendered };
        struct Deferred
        {
            Request req;
            Phase phase;
            int wait;
            std::function<bool(const Request&)> step;
        };
        std::vector<Deferred> s_Deferred;

        void Defer(const Request& r, Phase phase, int wait, std::function<bool(const Request&)> step)
        {
            s_Deferred.push_back({ r, phase, wait, std::move(step) });
        }

        // ---- Log ring ----

        // Last entries of every channel, for log.read. OnLogEntry runs on any thread; a SpinLock guards the ring
        // (short critical section, no OS wait).
        class LogRing final : public ILogSink
        {
        public:
            void OnLogEntry(const LogEntry& e) override
            {
                SpinLockGuard guard(m_Lock);
                m_Entries.push_back({ ++m_Seq, e.level, e.logger, e.message });
                if (m_Entries.size() > k_Capacity) m_Entries.pop_front();
            }

            // Copies the newest `limit` matches under the lock and builds JSON outside it: loggers spin on it.
            json Read(u64 since, int minLevel, const std::string& channel, u32 limit)
            {
                std::vector<Entry> picked;
                {
                    SpinLockGuard guard(m_Lock);
                    for (auto it = m_Entries.rbegin(); it != m_Entries.rend() && picked.size() < limit; ++it)
                    {
                        if (it->seq <= since) break;
                        if (static_cast<int>(it->level) < minLevel || (!channel.empty() && it->channel != channel)) continue;
                        picked.push_back(*it);
                    }
                }
                json out = json::array();
                for (auto it = picked.rbegin(); it != picked.rend(); ++it)
                    out.push_back({ { "seq", it->seq }, { "level", LevelName(it->level) }, { "channel", it->channel },
                                    { "message", it->message } });
                return out;
            }

            u64 LastSeq() { SpinLockGuard guard(m_Lock); return m_Seq; }

            static const char* LevelName(LogLevel l)
            {
                switch (l)
                {
                    case LogLevel::Trace: return "trace";
                    case LogLevel::Debug: return "debug";
                    case LogLevel::Info:  return "info";
                    case LogLevel::Warn:  return "warn";
                    case LogLevel::Error: return "error";
                    default:              return "critical";
                }
            }

        private:
            struct Entry { u64 seq; LogLevel level; std::string channel, message; };
            static constexpr std::size_t k_Capacity = 4096;
            SpinLock m_Lock;
            std::deque<Entry> m_Entries;
            u64 m_Seq = 0;
        };

        LogRing s_Log;
        u16 s_Port = 0;
        bool s_ProbeEnabled = false;
        u64 s_Frames = 0;   // editor frames since start (ImGui's frame count belongs to whichever context is current)
        u32 s_CaptureCount = 0;

        // ---- Helpers ----

        Scene& ActiveScene()
        {
            auto scene = Editor::GetActiveScene();
            if (!scene) Fail("no active scene", -32000);
            return *scene;
        }

        fs::path ResolvePath(const std::string& p)
        {
            fs::path path(p);
            if (path.is_relative() && FileSystem::HasProject()) path = FileSystem::ProjectPath(path);
            return path;
        }

        fs::path OutputPath(const json& params, const char* key, const char* ext, u32 sequence)
        {
            if (params.contains(key) && params[key].is_string()) return ResolvePath(params[key].get<std::string>());
            const char* tmp = std::getenv("TEMP");
            fs::path dir = fs::path(tmp ? tmp : ".") / "luth_control";
            return dir / fmt::format("capture_{}{}", sequence, ext);
        }

        // Command history is blocked while playing: an undoable edit would silently do nothing.
        void RequireEditing(const char* what)
        {
            if (CommandHistory::IsBlocked() || PlayModeController::GetState() != PlayState::Editing)
                Fail(std::string(what) + " is unavailable during Play", -32000);
        }

        const char* PlayStateName(PlayState s)
        {
            switch (s)
            {
                case PlayState::Playing: return "playing";
                case PlayState::Paused:  return "paused";
                default:                 return "editing";
            }
        }

        json Vec(const Vec3& v) { return { v.x, v.y, v.z }; }
        Vec3 ToVec3(const json& j, const char* what)
        {
            if (!j.is_array() || j.size() != 3) Fail(std::string(what) + " must be [x,y,z]");
            return { j[0].get<f32>(), j[1].get<f32>(), j[2].get<f32>() };
        }

        Entity FindEntityParam(Scene& scene, const json& params, const char* key = "entity")
        {
            if (!params.contains(key) || !params[key].is_string()) Fail(std::string("missing '") + key + "'");
            std::string err;
            Entity e = Reflect::FindEntity(scene, params[key].get<std::string>(), err);
            if (!e.IsValid()) Fail(err);
            return e;
        }

        EditorCamera* Camera()
        {
            auto* panel = Editor::GetPanel<ScenePanel>();
            return panel ? &panel->GetEditorCamera() : nullptr;
        }

        json SceneSummary()
        {
            json j = { { "path", Editor::GetScenePath().string() }, { "dirty", Editor::IsDirty() },
                       { "playState", PlayStateName(PlayModeController::GetState()) } };
            if (auto scene = Editor::GetActiveScene())
            {
                j["entities"] = scene->Registry().view<Component::ID>().size();
                j["environment"] = Reflect::EnvironmentType().Snapshot(&scene->GetEnvironment());
            }
            return j;
        }

        json FieldSchema(const Reflect::FieldInfo& f)
        {
            static const char* k_Types[] = { "bool", "int", "uint", "float", "float[]", "vec3", "quat", "uuid",
                                             "enum", "string", "entity", "json" };
            json j = { { "key", f.key }, { "label", f.label }, { "type", k_Types[static_cast<int>(f.type)] } };
            json flags = json::array();
            const std::pair<u32, const char*> names[] = { { Reflect::Serialize, "serialize" }, { Reflect::Edit, "edit" },
                { Reflect::ReadOnly, "readOnly" }, { Reflect::Color, "color" }, { Reflect::Euler, "euler" },
                { Reflect::Union, "union" }, { Reflect::Runtime, "runtime" } };
            for (const auto& [bit, name] : names) if (f.Has(bit)) flags.push_back(name);
            j["flags"] = flags;
            if (f.min != f.max) j["range"] = { f.min, f.max };
            if (!f.enumValues.empty())
            {
                json values = json::array();
                for (const auto& e : f.enumValues) values.push_back(e.name);
                j["values"] = values;
            }
            if (f.type == Reflect::FieldType::FloatArray) j["count"] = f.count;
            if (!f.tooltip.empty()) j["tooltip"] = f.tooltip;
            return j;
        }

        // ---- Methods ----

        using Handler = std::function<void(const Request&)>;

        void Ping(const Request& r)
        {
            Reply(r, { { "editor", "Luthien" }, { "version", GetVersionString() }, { "port", s_Port },
                       { "project", FileSystem::HasProject() ? FileSystem::ProjectPath().string() : "" },
                       { "frame", s_Frames }, { "scene", SceneSummary() } });
        }

        void SceneInfo(const Request& r) { Reply(r, SceneSummary()); }

        void SceneLoad(const Request& r)
        {
            RequireEditing("scene.load");   // Editor::OpenScene ignores the request in Play
            const std::string p = r.params.value("path", std::string{});
            if (p.empty()) Fail("missing 'path'");
            const fs::path path = ResolvePath(p);
            if (!fs::exists(path)) Fail("no scene at " + path.string());
            const bool prompt = r.params.value("prompt", false);
            if (Editor::IsDirty() && !prompt)
            {
                if (!r.params.value("force", false)) Fail("scene has unsaved changes: pass force or prompt", -32000);
                Editor::ResetDirtyState(false);
            }
            Editor::OpenScene(path);
            // With prompt and a dirty scene the editor raised "Unsaved Changes" instead of loading.
            Reply(r, { { "prompted", prompt && Editor::IsDirty() }, { "scene", SceneSummary() } });
        }

        void SceneSave(const Request& r)
        {
            if (Editor::GetScenePath().empty()) Fail("scene has no path yet", -32000);
            Editor::SaveScene();
            Reply(r, SceneSummary());
        }

        void SceneNew(const Request& r)
        {
            RequireEditing("scene.new");
            if (Editor::IsDirty() && !r.params.value("prompt", false))
            {
                if (!r.params.value("force", false)) Fail("scene has unsaved changes: pass force or prompt", -32000);
                Editor::ResetDirtyState(false);
            }
            Editor::NewScene();
            Reply(r, SceneSummary());
        }

        void EntityList(const Request& r)
        {
            Scene& scene = ActiveScene();
            const std::string filter = r.params.value("filter", std::string{});
            const u32 limit = r.params.value("limit", 500u);
            json out = json::array();
            for (auto [handle, id] : scene.Registry().view<Component::ID>().each())
            {
                Entity e{ handle, &scene };
                const std::string& name = e.GetName();
                if (!filter.empty() && name.find(filter) == std::string::npos) continue;
                json comps = json::array();
                for (const auto& info : Reflect::ComponentRegistry::All())
                    if (info.has(scene.Registry(), handle)) comps.push_back(info.name);
                out.push_back({ { "uuid", id.Value.ToString() }, { "name", name }, { "active", e.IsActive() },
                                { "parent", e.HasParent() ? e.GetParent().GetComponent<Component::ID>().Value.ToString() : "" },
                                { "components", comps } });
                if (out.size() >= limit) break;
            }
            Reply(r, out);
        }

        void EntityDelete(const Request& r)
        {
            RequireEditing("entity.delete");
            Scene& scene = ActiveScene();
            Entity e = FindEntityParam(scene, r.params);
            const std::string id = e.GetComponent<Component::ID>().Value.ToString();
            CommandHistory::Execute(std::make_unique<EntityDestroyCommand>(&scene, e));
            Reply(r, { { "deleted", id } });
        }

        void EntityDuplicate(const Request& r)
        {
            RequireEditing("entity.duplicate");
            Scene& scene = ActiveScene();
            Entity e = FindEntityParam(scene, r.params);
            auto* cmd = static_cast<EntityDuplicateCommand*>(
                CommandHistory::Execute(std::make_unique<EntityDuplicateCommand>(&scene, e)));
            Entity dup = cmd ? cmd->GetDuplicatedEntity() : Entity{};
            Reply(r, { { "uuid", dup.IsValid() ? dup.GetComponent<Component::ID>().Value.ToString() : "" } });
        }

        void ComponentSchema(const Request& r)
        {
            const std::string name = r.params.value("component", std::string{});
            json out = json::array();
            auto describe = [](const Reflect::TypeInfo& t, const std::string& key, const std::string& label) {
                json fields = json::array();
                for (const auto& f : t.fields) fields.push_back(FieldSchema(f));
                return json{ { "name", t.name }, { "key", key }, { "label", label }, { "fields", fields } };
            };
            for (const auto& info : Reflect::ComponentRegistry::All())
                if (name.empty() || info.Matches(name)) out.push_back(describe(info, info.key, info.label));
            if (name.empty() || name == "environment")
                out.push_back(describe(Reflect::EnvironmentType(), "environment", "Environment"));
            if (out.empty()) Fail("unknown component '" + name + "'");
            Reply(r, out);
        }

        void PropertyGet(const Request& r)
        {
            Reflect::PropertyRef ref;
            std::string err;
            if (!Reflect::Resolve(ActiveScene(), r.params.value("address", std::string{}), ref, err)) Fail(err);
            Reply(r, Reflect::GetProperty(ref));
        }

        // Component edits go through ComponentEditCommand so Ctrl+Z undoes them like an inspector edit.
        void PropertySet(const Request& r)
        {
            Scene& scene = ActiveScene();
            const std::string address = r.params.value("address", std::string{});
            if (!r.params.contains("value")) Fail("missing 'value'");
            Reflect::PropertyRef ref;
            std::string err;
            if (!Reflect::Resolve(scene, address, ref, err)) Fail(err);

            // During Play the edit is a live tweak of the simulated scene: no undo step, and the authored scene's
            // dirty flag is left alone (Stop restores the snapshot anyway).
            const bool editing = PlayModeController::GetState() == PlayState::Editing && !CommandHistory::IsBlocked();
            auto editState = [&]() { return ref.object ? ref.type->Save(ref.object, Reflect::ComponentInfo::k_EditState) : json{}; };
            const json old = editState();
            // MCP clients may stringify a JSON literal ("0.0" for 0.0); a value the field rejects as text is retried
            // as the literal it spells. Scene files keep the strict codec.
            if (!Reflect::SetProperty(ref, r.params["value"], err))
            {
                const json& v = r.params["value"];
                const json lit = v.is_string() ? json::parse(v.get<std::string>(), nullptr, false) : json{};
                std::string err2;
                if (lit.is_discarded() || lit.is_null() || lit.is_string() || !Reflect::SetProperty(ref, lit, err2)) Fail(err);
            }
            if (editing && ref.object)
            {
                std::unique_ptr<ICommand> cmd;
                if (ref.comp)
                {
                    auto c = std::make_unique<ComponentEditCommand>("Set " + address, &scene, ref.entity, *ref.comp, old, editState());
                    if (!c->IsNoOp()) cmd = std::move(c);
                }
                else
                {
                    auto c = std::make_unique<EnvironmentEditCommand>("Set " + address, &scene, old, editState());
                    if (!c->IsNoOp()) cmd = std::move(c);
                }
                if (cmd) CommandHistory::Execute(std::move(cmd));
            }
            if (editing) Editor::MarkDirty();
            Reply(r, { { "value", Reflect::GetProperty(ref) }, { "undoable", editing } });
        }

        void CameraGet(const Request& r)
        {
            EditorCamera* cam = Camera();
            if (!cam) Fail("no scene viewport", -32000);
            const EditorCameraPose pose = cam->CapturePose();
            Reply(r, { { "position", Vec(cam->GetPosition()) }, { "forward", Vec(cam->GetForwardDirection()) },
                       { "target", Vec(pose.focalPoint) }, { "distance", pose.distance }, { "yaw", pose.yaw },
                       { "pitch", pose.pitch }, { "fov", cam->GetFOV() }, { "near", cam->GetNearClip() },
                       { "far", cam->GetFarClip() } });
        }

        // Places the orbit camera at `position` looking at `target` (EditorCamera forward is
        // (cos yaw cos pitch, sin pitch, sin yaw cos pitch), in degrees).
        void CameraSet(const Request& r)
        {
            EditorCamera* cam = Camera();
            if (!cam) Fail("no scene viewport", -32000);
            EditorCameraPose pose = cam->CapturePose();
            const Vec3 eye    = r.params.contains("position") ? ToVec3(r.params["position"], "position") : cam->GetPosition();
            const Vec3 target = r.params.contains("target") ? ToVec3(r.params["target"], "target") : pose.focalPoint;
            const Vec3 d = target - eye;
            const f32 len = Math::Length(d);
            if (len < 1e-4f) Fail("position and target coincide");
            const Vec3 f = d / len;
            pose.focalPoint = target;
            pose.distance   = len;
            pose.pitch      = Math::Degrees(std::asin(Math::Clamp(f.y, -1.0f, 1.0f)));
            pose.yaw        = Math::Degrees(std::atan2(f.z, f.x));
            cam->ApplyPose(pose);
            if (r.params.contains("fov")) cam->SetFOV(r.params["fov"].get<f32>());
            CameraGet(r);
        }

        json MeanRgb8(const std::vector<u8>& px)
        {
            f64 sum[3] = {};
            const std::size_t n = px.size() / 4;
            for (std::size_t i = 0; i < n; ++i) for (int c = 0; c < 3; ++c) sum[c] += px[i * 4 + c];
            return n ? json{ sum[0] / n, sum[1] / n, sum[2] / n } : json::array();
        }

        // Reads the primary view's targets after `frames` rendered frames: LDR as the viewport shows it (PNG),
        // HDR as absolute linear radiance in nits unless `exposed` (.pfm keeps full precision, .hdr is RGBE).
        void Capture(const Request& r)
        {
            const int frames = std::max(1, r.params.value("frames", 3));
            const u32 seq = ++s_CaptureCount;
            Defer(r, Phase::Rendered, frames, [seq](const Request& req) {
                json result;
                const bool wantLdr = !req.params.contains("ldr") || !req.params["ldr"].is_boolean()
                                  || req.params["ldr"].get<bool>();
                const bool wantHdr = req.params.contains("hdr");
                if (wantLdr)
                {
                    std::vector<u8> px; u32 w = 0, h = 0;
                    if (!ScreenshotHarness::ReadLdrTarget(px, w, h)) { ReplyError(req, -32000, "LDR readback failed"); return true; }
                    const fs::path path = OutputPath(req.params, "ldr", ".png", seq);
                    std::error_code ec; fs::create_directories(path.parent_path(), ec);
                    if (!Image::SavePng(path, px.data(), w, h, 4)) { ReplyError(req, -32000, "cannot write " + path.string()); return true; }
                    result["ldr"] = { { "path", path.string() }, { "width", w }, { "height", h }, { "meanRgb", MeanRgb8(px) } };
                }
                if (wantHdr)
                {
                    std::vector<f32> px; u32 w = 0, h = 0; f32 pre = 1.0f;
                    if (!ScreenshotHarness::ReadHdrTarget(px, w, h, pre)) { ReplyError(req, -32000, "HDR readback failed"); return true; }
                    const bool exposed = req.params.value("exposed", false);
                    f64 lum = 0.0; f32 peak = 0.0f;
                    for (std::size_t i = 0; i + 3 < px.size(); i += 4)
                    {
                        if (!exposed) { px[i] /= pre; px[i + 1] /= pre; px[i + 2] /= pre; }
                        const f32 y = 0.2126f * px[i] + 0.7152f * px[i + 1] + 0.0722f * px[i + 2];
                        lum += y; peak = std::max(peak, y);
                    }
                    const fs::path path = OutputPath(req.params, "hdr", ".pfm", seq);
                    std::error_code ec; fs::create_directories(path.parent_path(), ec);
                    if (!ScreenshotHarness::WriteHdrFile(path, px.data(), w, h)) { ReplyError(req, -32000, "cannot write " + path.string()); return true; }
                    result["hdr"] = { { "path", path.string() }, { "width", w }, { "height", h }, { "exposed", exposed },
                                      { "meanLuminance", px.empty() ? 0.0 : lum / (px.size() / 4) },
                                      { "peakLuminance", peak }, { "preExposure", pre } };
                }
                Reply(req, result);
                return true;
            });
        }

        void LogRead(const Request& r)
        {
            static const std::pair<const char*, LogLevel> k_Levels[] = { { "trace", LogLevel::Trace },
                { "debug", LogLevel::Debug }, { "info", LogLevel::Info }, { "warn", LogLevel::Warn },
                { "error", LogLevel::Error } };
            int minLevel = static_cast<int>(LogLevel::Info);
            const std::string level = r.params.value("level", std::string("info"));
            for (const auto& [name, l] : k_Levels) if (level == name) minLevel = static_cast<int>(l);
            Reply(r, { { "lastSeq", s_Log.LastSeq() },
                       { "entries", s_Log.Read(r.params.value("since", u64{ 0 }), minLevel,
                                               r.params.value("channel", std::string{}), r.params.value("limit", 200u)) } });
        }

        void ValidationCount(const Request& r)
        {
            Reply(r, { { "errors", VulkanContext::ValidationErrorCount() } });
        }

        void GpuTimers(const Request& r)
        {
            auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
            if (!rs) Fail("no renderer", -32000);
            const RG::RenderGraphSnapshot& snap = rs->GetGraphSnapshot();
            json passes = json::array();
            for (const auto& p : snap.passes)
                if (!p.culled) passes.push_back({ { "name", p.name }, { "gpuMs", p.gpuTimeMs }, { "drawCalls", p.drawCalls } });
            Reply(r, { { "gpuSumMs", snap.totalGpuTimeMs }, { "gpuSpanMs", snap.gpuSpanMs },
                       { "frameMs", 1000.0f / std::max(ImGui::GetIO().Framerate, 0.001f) }, { "passes", passes } });
        }

        void Vram(const Request& r)
        {
            const VulkanAllocator::HeapBudget b = VulkanAllocator::GetDeviceLocalBudget();
            constexpr f64 k_MiB = 1024.0 * 1024.0;
            Reply(r, { { "usageMB", f64(b.usage) / k_MiB }, { "budgetMB", f64(b.budget) / k_MiB },
                       { "allocatedMB", f64(b.allocated) / k_MiB } });
        }

        // A viewport click at scene-panel pixel (x, y): the PickingSystem reads EntityID and the scene panel selects,
        // exactly as a mouse click would (hierarchy-aware). Replies with the selection once the pick resolved.
        void Pick(const Request& r)
        {
            auto* ps = SystemRegistry::GetSystem<PickingSystem>();
            if (!ps) Fail("no picking system", -32000);
            EditorSelection::ClearSelection();
            ps->RequestPick(r.params.value("x", 0), r.params.value("y", 0));
            auto tries = std::make_shared<int>(0);
            Defer(r, Phase::Editor, 2, [tries](const Request& req) {
                const auto& sel = EditorSelection::GetSelectedEntities();
                if (sel.empty() && ++*tries < 30) return false;
                json picked = json::array();
                for (const Entity& e : sel)
                    if (e.IsValid()) picked.push_back({ { "uuid", e.GetComponent<Component::ID>().Value.ToString() },
                                                        { "name", e.GetComponent<Component::Tag>().Value } });
                Reply(req, { { "picked", picked } });
                return true;
            });
        }

        // Runs where captures do: the render stage is idle, so pipelines can be rebuilt.
        void ShadersReload(const Request& r)
        {
            Defer(r, Phase::Rendered, 0, [](const Request& req) {
                // Exact library name, else every shader whose name contains it ("tonemap"), else all.
                const std::string want = req.params.value("name", std::string{});
                std::vector<std::string> names;
                if (!want.empty() && ShaderLibrary::GetAll().contains(want)) names.push_back(want);
                else
                    for (const auto& [name, shader] : ShaderLibrary::GetAll())
                        if (want.empty() || name.find(want) != std::string::npos) names.push_back(name);
                if (names.empty()) { ReplyError(req, -32602, "no shader matches '" + want + "'"); return true; }
                json ok = json::array(), failed = json::array();
                const u64 logBefore = s_Log.LastSeq();
                for (const auto& n : names) (ShaderLibrary::Reload(n) ? ok : failed).push_back(n);
                Reply(req, { { "reloaded", ok }, { "failed", failed },
                             { "errors", s_Log.Read(logBefore, static_cast<int>(LogLevel::Error), "", 50) } });
                return true;
            });
        }

        json PanelsJson()
        {
            json out = json::array();
            for (const auto& p : Editor::GetPanels())
            {
                // Visible/focused/docked are refreshed only while a panel is drawn, so a closed panel reports none.
                const bool open = p->IsOpen();
                out.push_back({ { "name", p->GetWindowID() }, { "open", open }, { "visible", open && p->IsVisible() },
                                { "focused", open && p->IsFocused() }, { "docked", open && p->IsDocked() } });
            }
            return out;
        }

        void EditorState(const Request& r)
        {
            json selection = json::array();
            for (const Entity& e : EditorSelection::GetSelectedEntities())
                if (e.IsValid()) selection.push_back({ { "uuid", e.GetComponent<Component::ID>().Value.ToString() },
                                                       { "name", e.GetName() } });
            json undo = json::array(), redo = json::array();
            for (const auto& c : CommandHistory::GetUndoStack()) undo.push_back(c->GetName());
            for (const auto& c : CommandHistory::GetRedoStack()) redo.push_back(c->GetName());
            json popups = json::array();
            for (const auto& w : UiProbe::WindowsJson()) if (w.value("popup", false)) popups.push_back(w["name"]);
            const UUID res = EditorSelection::GetSelectedResource();
            Reply(r, { { "scene", SceneSummary() }, { "panels", PanelsJson() }, { "popups", popups },
                       { "selection", selection }, { "selectedAsset", res.IsValid() ? res.ToString() : "" },
                       { "undo", undo }, { "redo", redo } });
        }

        // Same path as closing the window: a dirty scene raises "Unsaved Changes" unless force discards it.
        void EditorQuit(const Request& r)
        {
            if (r.params.value("force", false)) Editor::ResetDirtyState(false);
            const bool closing = Editor::RequestClose();
            if (closing) Editor::RequestQuit();
            Reply(r, { { "quitting", closing }, { "prompted", !closing } });
        }

        void EditorLayout(const Request& r)
        {
            Reply(r, { { "windows", UiProbe::WindowsJson() }, { "ini", UiProbe::LayoutIni() } });
        }

        void EditorUndo(const Request& r)
        {
            RequireEditing("editor.undo");
            if (!CommandHistory::CanUndo()) Fail("nothing to undo", -32000);
            const std::string name = CommandHistory::GetUndoName();
            CommandHistory::Undo();
            Reply(r, { { "undone", name } });
        }

        void EditorRedo(const Request& r)
        {
            RequireEditing("editor.redo");
            if (!CommandHistory::CanRedo()) Fail("nothing to redo", -32000);
            const std::string name = CommandHistory::GetRedoName();
            CommandHistory::Redo();
            Reply(r, { { "redone", name } });
        }

        void EditorSelect(const Request& r)
        {
            if (r.params.contains("asset"))
            {
                const std::string a = r.params["asset"].get<std::string>();
                UUID id = (a.size() == 36 && a[8] == '-') ? UUID::FromString(a) : AssetDatabase::GetUUID(ResolvePath(a));
                if (!id.IsValid()) Fail("unknown asset '" + a + "'");
                EditorSelection::SelectResource(id);
                Reply(r, { { "asset", id.ToString() } });
                return;
            }
            Scene& scene = ActiveScene();
            EditorSelection::ClearSelection();
            json picked = json::array();
            for (const auto& name : r.params.value("entities", json::array()))
            {
                std::string err;
                Entity e = Reflect::FindEntity(scene, name.get<std::string>(), err);
                if (!e.IsValid()) Fail(err);
                if (picked.empty()) EditorSelection::SelectEntity(e); else EditorSelection::AddEntity(e);
                picked.push_back(e.GetComponent<Component::ID>().Value.ToString());
            }
            Reply(r, { { "selection", picked } });
        }

        void UiItems(const Request& r)
        {
            // Items are the previous frame's; waiting one frame lets an edit or selection made by an earlier request
            // in this frame show up in them.
            Defer(r, Phase::Editor, 1, [](const Request& req) {
                Reply(req, UiProbe::ItemsJson(req.params.value("window", std::string{}),
                                              req.params.value("filter", std::string{})));
                return true;
            });
        }

        // Activation is queued for the next frame and its effect (a closed popup, a toggled box) shows on the
        // one after, so the reply waits two frames and reports the open popups by then.
        void UiClick(const Request& r)
        {
            const std::string label = r.params.value("label", std::string{});
            if (label.empty()) Fail("missing 'label'");
            Defer(r, Phase::Editor, 1, [](const Request& req) {
                std::string err;
                json item;
                const std::string button = req.params.value("button", std::string("left"));
                const int mouse = button == "right" ? 1 : button == "double" ? 2 : 0;
                if (!UiProbe::Click(req.params.value("label", std::string{}), req.params.value("window", std::string{}),
                                    req.params.value("index", 0u), mouse, req.params.value("contains", false), err, item))
                {
                    ReplyError(req, -32602, err);
                    return true;
                }
                Defer(req, Phase::Editor, mouse == 0 ? 2 : 7, [item](const Request& later) {
                    json popups = json::array();
                    for (const auto& w : UiProbe::WindowsJson()) if (w.value("popup", false)) popups.push_back(w["name"]);
                    Reply(later, { { "clicked", item }, { "popups", popups }, { "scene", SceneSummary() } });
                    return true;
                });
                return true;
            });
        }

        void UiPanel(const Request& r)
        {
            const std::string name = r.params.value("name", std::string{});
            for (const auto& p : Editor::GetPanels())
            {
                if (name != p->GetWindowID()) continue;
                if (r.params.contains("open")) p->SetOpen(r.params["open"].get<bool>());
                if (r.params.value("focus", false) && !UiProbe::FocusWindow(p->GetWindowID()))
                    Fail(name + " has no window this frame (closed?)", -32000);
                Reply(r, { { "name", name }, { "open", p->IsOpen() } });
                return;
            }
            Fail("no panel '" + name + "'");
        }

        void UiScreenshot(const Request& r)
        {
            const u32 seq = ++s_CaptureCount;
            Defer(r, Phase::Rendered, std::max(1, r.params.value("frames", 2)), [seq](const Request& req) {
                const fs::path path = OutputPath(req.params, "path", ".png", seq);
                u32 w = 0, h = 0;
                std::string err;
                if (UiProbe::Screenshot(path, w, h, err))
                    Reply(req, { { "path", path.string() }, { "width", w }, { "height", h } });
                else
                    ReplyError(req, -32000, err);
                return true;
            });
        }

        const std::unordered_map<std::string, Handler>& Handlers()
        {
            static const std::unordered_map<std::string, Handler> s_Handlers = {
                { "ping", Ping },
                { "scene.info", SceneInfo }, { "scene.load", SceneLoad }, { "scene.save", SceneSave },
                { "scene.new", SceneNew },
                { "entity.list", EntityList }, { "entity.delete", EntityDelete }, { "entity.duplicate", EntityDuplicate },
                { "component.schema", ComponentSchema },
                { "property.get", PropertyGet }, { "property.set", PropertySet },
                { "camera.get", CameraGet }, { "camera.set", CameraSet },
                { "capture", Capture },
                { "log.read", LogRead }, { "validation.count", ValidationCount }, { "gpu.timers", GpuTimers },
                { "vram", Vram }, { "pick", Pick },
                { "shaders.reload", ShadersReload },
                { "editor.state", EditorState }, { "editor.layout", EditorLayout },
                { "editor.quit", EditorQuit }, { "editor.undo", EditorUndo }, { "editor.redo", EditorRedo }, { "editor.select", EditorSelect },
                { "ui.items", UiItems }, { "ui.click", UiClick }, { "ui.panel", UiPanel },
                { "ui.screenshot", UiScreenshot },
            };
            return s_Handlers;
        }

        // Nothing a client sends may throw out of here: an escaped exception would take the editor down.
        void Dispatch(const std::string& text, u32 generation)
        {
            Request r;
            r.generation = generation;
            const json msg = json::parse(text, nullptr, false);
            if (msg.is_discarded() || !msg.is_object())
            {
                ReplyError(r, -32700, "parse error");
                return;
            }
            const bool notification = !msg.contains("id");
            if (!notification) r.id = msg["id"];
            if (!msg.contains("method") || !msg["method"].is_string()
                || (msg.contains("params") && !msg["params"].is_object()))
            {
                if (!notification) ReplyError(r, -32600, "invalid request");
                return;
            }
            r.method = msg["method"].get<std::string>();
            r.params = msg.value("params", json::object());
            const auto& handlers = Handlers();
            auto it = handlers.find(r.method);
            if (it == handlers.end())
            {
                if (!notification) ReplyError(r, -32601, "unknown method '" + r.method + "'");
                return;
            }
            try { it->second(r); }
            catch (const Failure& f)        { ReplyError(r, f.code, f.message); }
            catch (const std::exception& e) { ReplyError(r, -32603, e.what()); }
            catch (...)                     { ReplyError(r, -32603, "internal error"); }
        }

        void RunDeferred(Phase phase)
        {
            // Steps may defer follow-ups, so run over a snapshot and keep the survivors.
            std::vector<Deferred> current;
            current.swap(s_Deferred);
            std::vector<Deferred> keep;
            for (auto& d : current)
            {
                if (d.phase != phase || d.wait-- > 0) { keep.push_back(std::move(d)); continue; }
                bool done = true;
                try { done = d.step(d.req); }
                catch (const Failure& f)        { ReplyError(d.req, f.code, f.message); }
                catch (const std::exception& e) { ReplyError(d.req, -32603, e.what()); }
                catch (...)                     { ReplyError(d.req, -32603, "internal error"); }
                if (!done) keep.push_back(std::move(d));
            }
            for (auto& d : s_Deferred) keep.push_back(std::move(d));
            s_Deferred.swap(keep);
        }
    }

    void ControlChannel::ParseArgs(int argc, char** argv)
    {
        for (int i = 1; i + 1 < argc; ++i)
            if (std::strcmp(argv[i], "--control-port") == 0)
            {
                const long port = std::strtol(argv[i + 1], nullptr, 10);
                if (port > 0 && port < 65536) s_Port = static_cast<u16>(port);
            }
    }

    void ControlChannel::Init()
    {
        if (s_Port == 0) return;   // opt-in: no flag, no socket
        // Nothing is registered unless the socket is up: Shutdown only unwinds a running server.
        if (!ControlServer::Start(s_Port)) return;
        Log::AddSink(&s_Log);
        UiProbe::Install();
    }

    void ControlChannel::Shutdown()
    {
        if (!ControlServer::IsRunning()) return;
        ControlServer::Stop();
        Log::RemoveSink(&s_Log);
        UiProbe::SetEnabled(false);
    }

    void ControlChannel::OnEditorFrame()
    {
        if (!ControlServer::IsRunning()) return;
        ++s_Frames;

        // Item recording costs a little per widget; only pay it while a client is connected.
        const bool client = ControlServer::HasClient();
        if (client != s_ProbeEnabled) { UiProbe::SetEnabled(client); s_ProbeEnabled = client; }
        UiProbe::BeginFrame();

        RunDeferred(Phase::Editor);
        std::string text;
        u32 generation = 0;
        for (u32 n = 0; n < 32 && ControlServer::PopRequest(text, generation); ++n)
            Dispatch(text, generation);
    }

    void ControlChannel::OnFrameRendered()
    {
        if (!ControlServer::IsRunning() || s_Deferred.empty()) return;
        RunDeferred(Phase::Rendered);
    }
}
