#include "luthpch.h"
#include "luth/scene/reflection/Reflection.h"
#include "luth/scene/Scene.h"
#include "luth/scene/SceneEnvironment.h"
#include "luth/scene/components/Common.h"

#include <cctype>

namespace Luth::Reflect
{
    namespace
    {
        bool EqualsNoCase(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i)
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            return true;
        }
    }

    const char* FieldInfo::EnumName(i64 v) const
    {
        for (const auto& e : enumValues)
            if (e.value == v) return e.name;
        return nullptr;
    }

    bool FieldInfo::EnumValue(std::string_view name, i64& out) const
    {
        for (const auto& e : enumValues)
            if (EqualsNoCase(e.name, name)) { out = e.value; return true; }
        return false;
    }

    json Codec<Entity>::To(const FieldInfo& f, const Entity& e)
    {
        if (e.IsValid() && e.HasComponent<Component::ID>())
            return e.GetComponent<Component::ID>().Value.ToString();
        return f.Has(OmitInvalid) ? json(nullptr) : json(std::string{});
    }

    bool FieldInfo::Set(void* obj, const json& v, Scene* scene) const
    {
        if (type != FieldType::EntityRef || !setEntity) return Set(obj, v);
        if (v.is_null() || (v.is_string() && v.get<std::string>().empty())) { setEntity(obj, Entity{}); return true; }
        if (!v.is_string() || !scene) return false;
        Entity target = scene->FindEntityByUUID(UUID::FromString(v.get<std::string>()));
        if (!target.IsValid()) return false;
        setEntity(obj, target);
        if (onSet) onSet(obj);
        return true;
    }

    const json* FindPath(const json& j, std::string_view path)
    {
        const json* cur = &j;
        while (!path.empty())
        {
            const std::size_t dot = path.find('.');
            const std::string part(path.substr(0, dot));
            if (!cur->is_object()) return nullptr;
            auto it = cur->find(part);
            if (it == cur->end()) return nullptr;
            cur = &*it;
            path = (dot == std::string_view::npos) ? std::string_view{} : path.substr(dot + 1);
        }
        return cur;
    }

    void SetPath(json& j, std::string_view path, json value)
    {
        json* cur = &j;
        for (;;)
        {
            const std::size_t dot = path.find('.');
            if (dot == std::string_view::npos) { (*cur)[std::string(path)] = std::move(value); return; }
            cur = &(*cur)[std::string(path.substr(0, dot))];
            path = path.substr(dot + 1);
        }
    }

    const FieldInfo* TypeInfo::Find(std::string_view key) const
    {
        for (const auto& f : fields)
            if (f.key == key) return &f;
        for (const auto& f : fields)
            if (EqualsNoCase(f.key, key)) return &f;
        return nullptr;
    }

    json TypeInfo::Save(const void* obj, u32 include) const
    {
        json j = json::object();
        for (const auto& f : fields)
        {
            if (!f.Included(obj, include)) continue;
            json v = f.Get(obj);
            if (v.is_null()) continue;
            SetPath(j, f.key, std::move(v));
        }
        return j;
    }

    void TypeInfo::Load(void* obj, const json& j, bool applyDefaults, u32 include) const
    {
        for (const auto& f : fields)
        {
            if (f.type == FieldType::EntityRef || !f.Included(obj, include)) continue;
            if (const json* v = FindPath(j, f.key))
                f.Set(obj, *v);
            else if (applyDefaults && !f.loadDefault.is_null())
                f.Set(obj, f.loadDefault);
        }
    }

    json TypeInfo::Snapshot(const void* obj) const
    {
        json j = json::object();
        for (const auto& f : fields)
        {
            if (f.Has(Union) && !f.Visible(obj)) continue;
            SetPath(j, f.key, f.Get(obj));
        }
        return j;
    }

    const TypeInfo& EnvironmentType()
    {
        static const TypeInfo info = [] {
            TypeInfo t;
            t.name = "Environment";
            TypeBuilder<SceneEnvironment> b(t);
            b.Property<UUID>("sky.hdri", "Sky HDRI",
                    [](const SceneEnvironment& e) { return e.sky.hdri; },
                    [](SceneEnvironment& e, UUID v) { e.sky.hdri = v; })
                .Asset(AssetType::Environment)
             .Property<f32>("sky.intensity", "Sky Intensity (nits)",
                    [](const SceneEnvironment& e) { return e.sky.intensity; },
                    [](SceneEnvironment& e, f32 v) { e.sky.intensity = v; })
                .Range(10.0f, 0.0f, 1.0e6f)
             .Property<f32>("sky.rotation", "Sky Rotation (deg)",
                    [](const SceneEnvironment& e) { return e.sky.rotationDeg; },
                    [](SceneEnvironment& e, f32 v) { e.sky.rotationDeg = v; })
                .Range(0.5f, -360.0f, 360.0f)
             .Property<f32>("sky.sunThreshold", "Sun Threshold",
                    [](const SceneEnvironment& e) { return e.sky.sunThreshold; },
                    [](SceneEnvironment& e, f32 v) { e.sky.sunThreshold = v; })
                .Range(0.5f, 0.0f, 4096.0f)
             .Property<f32>("exposure.ev100", "EV100",
                    [](const SceneEnvironment& e) { return e.exposure.ev100; },
                    [](SceneEnvironment& e, f32 v) { e.exposure.ev100 = v; })
                .Range(0.05f, -10.0f, 25.0f)
             .Property<bool>("fog.enabled", "Fog",
                    [](const SceneEnvironment& e) { return e.fog.enabled; },
                    [](SceneEnvironment& e, bool v) { e.fog.enabled = v; })
             .Property<f32>("fog.extinction", "Fog Extinction (1/m)",
                    [](const SceneEnvironment& e) { return e.fog.extinction; },
                    [](SceneEnvironment& e, f32 v) { e.fog.extinction = v; })
                .Range(0.001f, 0.0f, 10.0f)
             .Property<f32>("fog.baseHeight", "Fog Base Height (m)",
                    [](const SceneEnvironment& e) { return e.fog.baseHeight; },
                    [](SceneEnvironment& e, f32 v) { e.fog.baseHeight = v; })
                .Range(0.1f, -10000.0f, 10000.0f)
             .Property<f32>("fog.falloff", "Fog Height Falloff (1/m)",
                    [](const SceneEnvironment& e) { return e.fog.falloff; },
                    [](SceneEnvironment& e, f32 v) { e.fog.falloff = v; })
                .Range(0.001f, 0.0f, 10.0f)
             .Property<f32>("fog.height", "Fog Height (m)",
                    [](const SceneEnvironment& e) { return e.fog.height; },
                    [](SceneEnvironment& e, f32 v) { e.fog.height = v; })
                .Range(1.0f, 0.0f, 100000.0f)
             .Property<Vec3>("fog.albedo", "Fog Albedo",
                    [](const SceneEnvironment& e) { return e.fog.albedo; },
                    [](SceneEnvironment& e, Vec3 v) { e.fog.albedo = v; }, Default | Color)
             .Property<f32>("fog.anisotropy", "Fog Anisotropy (g)",
                    [](const SceneEnvironment& e) { return e.fog.anisotropy; },
                    [](SceneEnvironment& e, f32 v) { e.fog.anisotropy = v; })
                .Range(0.01f, -0.95f, 0.95f);
            return t;
        }();
        return info;
    }
}
