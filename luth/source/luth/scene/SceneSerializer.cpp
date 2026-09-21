#include "luthpch.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/scene/reflection/ComponentRegistry.h"

#include <nlohmann/json.hpp>
#include <fstream>
#include <unordered_set>

namespace Luth
{
    using json = nlohmann::json;
    using namespace Component;

    // ---- Serialize a Single Entity ----

    // Entity header (identity, activity, hierarchy) then every registered component under its own key.
    static json SerializeEntity(Entity entity)
    {
        json j;
        j["uuid"]   = entity.GetComponent<ID>().Value.ToString();
        j["tag"]    = entity.GetComponent<Tag>().Value;
        j["active"] = entity.IsActive();
        if (entity.HasComponent<Bone>()) j["bone"] = true;   // skeleton-joint marker
        j["parent"] = entity.HasParent() ? entity.GetParent().GetComponent<ID>().Value.ToString() : std::string{};

        entt::registry& reg = entity.GetScene()->Registry();
        const entt::entity handle = (entt::entity)entity;
        for (const Reflect::ComponentInfo& info : Reflect::ComponentRegistry::All())
        {
            if (!info.Serialized() || !info.has(reg, handle)) continue;
            j[info.key] = info.Save(info.get(reg, handle));
        }
        return j;
    }

    // ---- Depth-First Traversal (parents before children) ----

    static void CollectEntitiesDFS(Entity entity, std::vector<Entity>& out)
    {
        out.push_back(entity);
        for (Entity child : entity.GetChildren()) {
            CollectEntitiesDFS(child, out);
        }
    }

    // ---- Save ----

    // v2: photometric units (lights in lux / cd) + the "environment" block (sky, exposure).
    static constexpr int kSceneVersion = 2;
    static f32 s_LegacySkyIntensity = 1.0f;

    void SceneSerializer::SetLegacySkyIntensity(f32 iblIntensity) { s_LegacySkyIntensity = iblIntensity; }
    f32  SceneSerializer::GetLegacySkyIntensity() { return s_LegacySkyIntensity; }

    // Mechanical conversion of a v1 scene: every unitless emitter value v becomes v x kLegacyUnitScale and the
    // scene exposes at kLegacyReferenceEV100, so it renders exactly as before. Root loads only: entity
    // snapshots (undo, duplicate) carry no version and are always current. see PhotometricUnits.h
    static void MigrateLegacyUnits(Scene& scene)
    {
        const f32 k = Units::kLegacyUnitScale;
        u32 lights = 0;
        for (auto e : scene.Registry().view<DirectionalLight>()) { scene.Registry().get<DirectionalLight>(e).Intensity *= k; ++lights; }
        for (auto e : scene.Registry().view<PointLight>())       { scene.Registry().get<PointLight>(e).Intensity *= k; ++lights; }
        for (auto e : scene.Registry().view<SpotLight>())        { scene.Registry().get<SpotLight>(e).Intensity *= k; ++lights; }

        SceneEnvironment& env = scene.GetEnvironment();
        env.sky.intensity     = k * s_LegacySkyIntensity;
        env.exposure.ev100    = Units::kLegacyReferenceEV100;
        env.sky.sunThreshold  = 0.0f;   // v1 lit with the whole HDRI; extraction is an opt-in look change
        LH_LOG(Scene, info, "SceneSerializer: converted v1 scene to photometric units ({} lights x {}, EV100 {})",
               lights, k, env.exposure.ev100);
    }

    std::string SceneSerializer::SaveToString(const Scene& scene)
    {
        // Collect entities in depth-first order (parents before children)
        std::vector<Entity> ordered;
        for (Entity root : scene.GetRootEntities()) {
            CollectEntitiesDFS(root, ordered);
        }

        json root;
        root["version"] = kSceneVersion;

        root["environment"] = Reflect::EnvironmentType().Save(&scene.GetEnvironment());

        json entities = json::array();
        for (Entity entity : ordered) {
            entities.push_back(SerializeEntity(entity));
        }
        root["entities"] = entities;

        return root.dump(4);
    }

    bool SceneSerializer::Save(const Scene& scene, const fs::path& path)
    {
        std::ofstream file(path);
        if (!file.is_open()) {
            LH_LOG(Scene, error, "SceneSerializer::Save - failed to open '{}'", path.string());
            return false;
        }

        file << SaveToString(scene);
        file.close();

        LH_LOG(Scene, info, "Scene saved to '{}'", path.string());
        return true;
    }

    // ---- Load ----

    bool SceneSerializer::Load(Scene& scene, const fs::path& path)
    {
        std::ifstream file(path);
        if (!file.is_open()) {
            LH_LOG(Scene, error, "SceneSerializer::Load - failed to open '{}'", path.string());
            return false;
        }

        std::string contents((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
        file.close();

        if (!LoadFromString(scene, contents, /*preserveAssets=*/false)) {
            LH_LOG(Scene, error, "SceneSerializer::Load - failed to load '{}'", path.string());
            return false;
        }

        LH_LOG(Scene, info, "Scene loaded from '{}'", path.string());
        return true;
    }

    // One entity from its JSON record. Entity references (bone-attachment targets) and the hierarchy are linked
    // by the caller once every record of the batch exists.
    static Entity DeserializeEntity(Scene& scene, const json& ej, std::vector<Reflect::ComponentRegistry::PendingRef>& refs)
    {
        Entity entity = scene.CreateEntity(ej.value("tag", "Entity"));

        const std::string uuidStr = ej.value("uuid", "");
        if (!uuidStr.empty())
            entity.GetComponent<ID>().Value = UUID::FromString(uuidStr);

        entity.SetActive(ej.value("active", true));
        entt::registry& reg = scene.Registry();
        const entt::entity handle = (entt::entity)entity;
        if (ej.value("bone", false)) reg.emplace<Bone>(handle);

        for (const Reflect::ComponentInfo& info : Reflect::ComponentRegistry::All())
        {
            if (!info.Serialized()) continue;
            auto it = ej.find(info.key);
            if (it == ej.end()) continue;
            info.emplaceFromJson(info, reg, handle, *it);
            Reflect::ComponentRegistry::CollectRefs(info, *it, handle, refs);
        }
        return entity;
    }

    // Writes deferred entity references, looking the UUID up in the batch first, then in the live scene.
    template<typename Resolve>
    static void LinkRefs(Scene& scene, const std::vector<Reflect::ComponentRegistry::PendingRef>& refs, Resolve&& resolve)
    {
        for (const auto& ref : refs)
        {
            Entity target = resolve(ref.uuid.get<std::string>());
            if (!target.IsValid())
                LH_LOG(Scene, warn, "SceneSerializer: {} target '{}' not found", ref.comp->name, ref.uuid.get<std::string>());
            Reflect::ComponentRegistry::ResolveRef(scene, ref, target);
        }
    }

    bool SceneSerializer::LoadFromString(Scene& scene, std::string_view jsonStr, bool preserveAssets)
    {
        json root;
        try {
            root = json::parse(jsonStr);
        }
        catch (const json::parse_error& e) {
            LH_LOG(Scene, error, "SceneSerializer::LoadFromString - parse error: {}", e.what());
            return false;
        }

        if (!root.contains("entities") || !root["entities"].is_array()) {
            LH_LOG(Scene, error, "SceneSerializer::LoadFromString - invalid scene format (missing entities array)");
            return false;
        }

        // Clear existing scene. preserveAssets=true keeps Scene::m_HeldAssets alive; used by play-mode
        // Stop so AssetManager doesn't re-resolve every mesh/texture on restore.
        if (preserveAssets) scene.ClearPreservingAssets();
        else                scene.Clear();

        // ---- Pass 1: create all entities, populate components ----
        std::unordered_map<std::string, Entity> uuidToEntity;
        std::vector<std::pair<Entity, std::string>> parentLinks;     // {child, parentUUID}
        std::vector<Reflect::ComponentRegistry::PendingRef> refs;

        for (const auto& ej : root["entities"]) {
            Entity entity = DeserializeEntity(scene, ej, refs);
            const std::string uuidStr = ej.value("uuid", "");

            // Store for hierarchy reconstruction
            uuidToEntity[uuidStr] = entity;

            std::string parentUUID = ej.value("parent", "");
            if (!parentUUID.empty()) {
                parentLinks.push_back({ entity, parentUUID });
            }
        }

        // ---- Pass 2: reconstruct hierarchy ----
        for (auto& [child, parentUUID] : parentLinks) {
            auto it = uuidToEntity.find(parentUUID);
            if (it != uuidToEntity.end()) {
                child.SetParent(it->second);
            }
            else {
                LH_LOG(Scene, warn, "SceneSerializer::LoadFromString - parent UUID '{}' not found for entity '{}'",
                    parentUUID, child.GetName());
            }
        }

        LinkRefs(scene, refs, [&](const std::string& uuid) {
            auto it = uuidToEntity.find(uuid);
            return (it != uuidToEntity.end()) ? it->second : Entity{};
        });

        SceneEnvironment& env = scene.GetEnvironment();
        env = {};
        if (root.contains("environment") && root["environment"].is_object())
            Reflect::EnvironmentType().Load(&env, root["environment"]);
        if (root.value("version", 1) < 2)
            MigrateLegacyUnits(scene);

        LH_LOG(Scene, info, "Scene loaded ({} entities)", uuidToEntity.size());
        return true;
    }

    json SceneSerializer::SerializeEntitySubtree(Entity root)
    {
        std::vector<Entity> ordered;
        CollectEntitiesDFS(root, ordered);
        json arr = json::array();
        std::unordered_set<std::string> inside;
        for (Entity e : ordered)
        {
            arr.push_back(SerializeEntity(e));
            inside.insert(arr.back()["uuid"].get<std::string>());
        }

        // References from outside into the subtree (a prop attached to a deleted skeleton) hold entity handles
        // that die with it; record them so a restore can point them at the recreated entities.
        Scene& scene = *root.GetScene();
        entt::registry& reg = scene.Registry();
        for (const Reflect::ComponentInfo& info : Reflect::ComponentRegistry::All())
        {
            bool hasRef = false;
            for (const auto& f : info.fields) hasRef |= f.type == Reflect::FieldType::EntityRef;
            if (!hasRef || info.IsTag()) continue;
            for (auto [handle, id] : reg.view<ID>().each())
            {
                if (!info.has(reg, handle) || inside.contains(id.Value.ToString())) continue;
                const void* comp = info.get(reg, handle);
                for (const auto& f : info.fields)
                {
                    if (f.type != Reflect::FieldType::EntityRef) continue;
                    const json target = f.Get(comp);
                    if (target.is_string() && inside.contains(target.get<std::string>()))
                        arr.push_back({ { "inbound", { { "owner", id.Value.ToString() }, { "component", info.key },
                                                       { "field", f.key }, { "target", target } } } });
                }
            }
        }
        return arr;
    }

    void SceneSerializer::DeserializeEntitySubtree(Scene& scene, const json& snapshot)
    {
        if (!snapshot.is_array() || snapshot.empty()) return;

        std::unordered_map<std::string, Entity> uuidToEntity;
        std::vector<std::pair<Entity, std::string>> parentLinks;
        std::vector<Reflect::ComponentRegistry::PendingRef> refs;
        for (const auto& ej : snapshot)
        {
            if (!ej.contains("uuid")) continue;
            Entity entity = DeserializeEntity(scene, ej, refs);
            uuidToEntity[ej.value("uuid", "")] = entity;
            const std::string parentUUID = ej.value("parent", "");
            if (!parentUUID.empty()) parentLinks.push_back({ entity, parentUUID });
        }

        // A subtree's root may hang off an entity outside the snapshot, so fall back to the live scene.
        auto resolve = [&](const std::string& uuid) {
            auto it = uuidToEntity.find(uuid);
            return (it != uuidToEntity.end()) ? it->second : scene.FindEntityByUUID(UUID::FromString(uuid));
        };
        for (auto& [child, parentUUID] : parentLinks)
            if (Entity parent = resolve(parentUUID); parent.IsValid())
            {
                scene.RemoveFromRoots(child);
                child.SetParent(parent);
            }
        LinkRefs(scene, refs, resolve);

        for (const auto& ej : snapshot)
        {
            if (!ej.contains("inbound")) continue;
            const json& in = ej["inbound"];
            Entity owner = scene.FindEntityByUUID(UUID::FromString(in.value("owner", std::string{})));
            const Reflect::ComponentInfo* info = Reflect::ComponentRegistry::Find(in.value("component", std::string{}));
            if (!owner.IsValid() || !info || !info->has(scene.Registry(), (entt::entity)owner)) continue;
            if (const Reflect::FieldInfo* f = info->Find(in.value("field", std::string{})))
                f->Set(info->get(scene.Registry(), (entt::entity)owner), in["target"], &scene);
        }
    }
}
