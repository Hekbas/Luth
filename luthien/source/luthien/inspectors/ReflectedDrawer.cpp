#include "lepch.h"
#include "luthien/inspectors/ReflectedDrawer.h"
#include "luthien/commands/ComponentEditCommand.h"
#include "luthien/CommandHistory.h"
#include "luthien/widgets/Widgets.h"

#include <imgui.h>

#include <map>
#include <tuple>

namespace Luth
{
    using namespace Reflect;

    namespace
    {
        // Component state when an edit began, keyed by entity and field; taken on the first changed frame so a
        // drag records one undo step from its start. An entry is kept alive only while some item is active, so
        // an edit that never commits (window closed mid-drag) cannot leak its state into a later undo.
        struct PendingEdit { json before; int lastFrame = 0; };
        using PendingKey = std::tuple<u64, u64, ImGuiID>;

        std::map<PendingKey, PendingEdit>& PendingEdits()
        {
            static std::map<PendingKey, PendingEdit> s_Pending;
            return s_Pending;
        }

        void ExpirePending(const UUID& entity)
        {
            const int frame = ImGui::GetFrameCount();
            const bool active = ImGui::IsAnyItemActive();
            auto& pending = PendingEdits();
            for (auto it = pending.begin(); it != pending.end();)
            {
                if (std::get<0>(it->first) == entity.GetHalf0() && std::get<1>(it->first) == entity.GetHalf1())
                {
                    if (active) it->second.lastFrame = frame;
                    else if (it->second.lastFrame < frame - 1) { it = pending.erase(it); continue; }
                }
                ++it;
            }
        }

        // One field's widget over a temporary of its C++ type. Returns the edit state and, when changed, the
        // new value as JSON.
        UI::EditState DrawField(const FieldInfo& f, const json& value, json& out, Scene* scene)
        {
            const char* label = f.label.c_str();
            UI::EditState st;
            switch (f.type)
            {
                case FieldType::Bool:
                {
                    bool v = value.get<bool>();
                    st = UI::Property(label, v);
                    out = v;
                    break;
                }
                case FieldType::Int:
                case FieldType::UInt:
                {
                    int v = value.get<int>();
                    st = UI::Property(label, v, static_cast<int>(f.min), static_cast<int>(f.max));
                    out = v;
                    break;
                }
                case FieldType::Float:
                {
                    f32 v = value.get<f32>();
                    st = UI::Property(label, v, f.speed, f.min, f.max);
                    out = v;
                    break;
                }
                case FieldType::FloatArray:
                {
                    out = value;
                    for (u32 i = 0; i < f.count && i < value.size(); ++i)
                    {
                        f32 v = value[i].get<f32>();
                        const std::string item = f.label + " " + std::to_string(i);
                        UI::EditState s = UI::Property(item.c_str(), v, f.speed, f.min, f.max);
                        out[i] = v;
                        st.changed |= s.changed;
                        st.committed |= s.committed;
                    }
                    break;
                }
                case FieldType::Vec3:
                {
                    Vec3 v{ value[0].get<f32>(), value[1].get<f32>(), value[2].get<f32>() };
                    st = f.Has(Color) ? UI::PropertyColorLinear(label, v) : UI::Property(label, v, f.speed, f.resetValue);
                    out = { v.x, v.y, v.z };
                    break;
                }
                case FieldType::Quat:
                {
                    const Quat q(value[0].get<f32>(), value[1].get<f32>(), value[2].get<f32>(), value[3].get<f32>());
                    Vec3 euler = Math::Degrees(Math::EulerAngles(q));
                    st = UI::Property(label, euler, 0.5f);
                    out = { euler.x, euler.y, euler.z };   // Codec<Quat> reads a 3-array as Euler degrees
                    break;
                }
                case FieldType::UUID:
                {
                    UUID v = value.is_string() ? UUID::FromString(value.get<std::string>()) : UUID::Invalid();
                    st = UI::PropertyAsset(label, v, f.assetType);
                    out = v.ToString();
                    break;
                }
                case FieldType::Enum:
                {
                    std::vector<const char*> names;
                    int index = 0;
                    for (std::size_t i = 0; i < f.enumValues.size(); ++i)
                    {
                        names.push_back(f.enumValues[i].name);
                        const bool match = value.is_string() ? value.get<std::string>() == f.enumValues[i].name
                                                             : value.get<i64>() == f.enumValues[i].value;
                        if (match) index = static_cast<int>(i);
                    }
                    st = UI::PropertyCombo(label, index, names.data(), static_cast<int>(names.size()));
                    out = f.enumValues[index].name;
                    break;
                }
                case FieldType::String:
                {
                    std::string v = value.get<std::string>();
                    st = UI::Property(label, v);
                    out = v;
                    break;
                }
                case FieldType::EntityRef:
                {
                    UI::PropertyLabel(label);
                    Entity target = (value.is_string() && scene)
                        ? scene->FindEntityByUUID(UUID::FromString(value.get<std::string>())) : Entity{};
                    ImGui::TextUnformatted(target.IsValid() ? target.GetName().c_str() : "None");
                    break;
                }
                case FieldType::Custom:
                    break;
            }
            if (!f.tooltip.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", f.tooltip.c_str());
            return st;
        }
    }

    void DrawReflectedFields(Entity entity, const ComponentInfo& info)
    {
        Scene* scene = entity.GetScene();
        entt::registry& reg = scene->Registry();
        const entt::entity handle = (entt::entity)entity;
        void* comp = info.get(reg, handle);
        if (!comp || !UI::BeginProperties(info.key.c_str())) return;

        const UUID entityId = entity.GetComponent<Component::ID>().Value;
        ExpirePending(entityId);
        json before = info.SaveEditState(comp);
        for (std::size_t i = 0; i < info.fields.size(); ++i)
        {
            const FieldInfo& f = info.fields[i];
            if (!f.Has(Edit) || f.type == FieldType::Custom || !f.Visible(comp)) continue;

            ImGui::PushID(static_cast<int>(i));
            const PendingKey id{ entityId.GetHalf0(), entityId.GetHalf1(), ImGui::GetID("##field") };
            json next;

            if (f.Has(ReadOnly)) ImGui::BeginDisabled();
            const UI::EditState st = DrawField(f, f.Get(comp), next, scene);
            if (f.Has(ReadOnly)) ImGui::EndDisabled();

            auto& pending = PendingEdits();
            if (st.changed && !f.Has(ReadOnly))
            {
                auto [entry, fresh] = pending.try_emplace(id, PendingEdit{ before, 0 });
                entry->second.lastFrame = ImGui::GetFrameCount();
                if (f.Set(comp, next, scene)) info.patch(reg, handle);
                before = info.SaveEditState(comp);
            }
            if (st.committed && !f.Has(ReadOnly))
            {
                auto it = pending.find(id);
                json old = (it != pending.end()) ? std::move(it->second.before) : std::move(before);
                if (it != pending.end()) pending.erase(it);

                auto cmd = std::make_unique<ComponentEditCommand>("Change " + info.label + " " + f.label, scene, handle,
                                                                  info, std::move(old), info.SaveEditState(comp), f.key);
                if (!cmd->IsNoOp()) CommandHistory::Execute(std::move(cmd));
                before = info.SaveEditState(comp);
            }
            ImGui::PopID();

            // A union tag change hides fields drawn above; stop for this frame so none use a stale layout.
            if (st.committed && f.onSet) break;
        }
        UI::EndProperties();
    }
}
