#include "luthpch.h"
#include "luth/scene/AssetLinks.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Components.h"
#include "luth/scene/ModelReload.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetManager.h"

#include <unordered_map>
#include <unordered_set>

namespace Luth::AssetLinks
{
    using namespace Component;

    namespace
    {
        // A resident asset without a database entry is live too (built at runtime).
        bool IsDead(const UUID& id)
        {
            return id.IsValid() && !AssetDatabase::Exists(id) && !AssetManager::GetAsset<Asset>(id);
        }

        std::vector<UUID> TexturesOf(const Material& m)
        {
            std::vector<UUID> ids;
            for (const MapInfo& map : m.GetTextures())
                if (map.Uuid.IsValid() && map.useTexture) ids.push_back(map.Uuid);
            for (const MaterialProperty& p : m.GetGraph().properties)
                if (p.texture.IsValid()) ids.push_back(p.texture);
            return ids;
        }
    }

    // The bake falls back to another sky without an error; a full decode here would double its cost, so this reads the
    // Radiance signature only.
    static bool ReadableSky(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        char magic[2] = {};
        if (!in.read(magic, 2)) return false;
        return path.extension() != ".hdr" || (magic[0] == '#' && magic[1] == '?');
    }

    std::string Report::Describe() const
    {
        std::string s;
        auto add = [&s](const std::string& part) { s += (s.empty() ? "" : ", ") + part; };
        const std::string of = " of " + std::to_string(renderers) + " renderers";
        if (deadMaterials) add(std::to_string(deadMaterials) + of + " name a material that does not exist");
        if (deadModels)    add(std::to_string(deadModels) + of + " name a model that does not exist");
        if (deadTextures)  add(std::to_string(texturedMaterials) + " material(s) name " + std::to_string(deadTextures)
                               + " texture(s) that do not exist");
        if (failedLoads)   add(std::to_string(failedLoads) + " asset(s) exist but could not be loaded");
        if (deadSky)       add("the sky names an environment map that does not exist");
        return s;
    }

    Report Check(const Scene& scene)
    {
        Report r;
        std::unordered_map<UUID, bool, UUIDHash> dead;   // thousands of renderers share a few hundred ids
        auto isDead = [&dead](const UUID& id) {
            auto [it, first] = dead.try_emplace(id, false);
            if (first) it->second = IsDead(id);
            return it->second;
        };
        std::unordered_set<UUID, UUIDHash> seen, named;   // named: every live id the scene uses
        for (auto [e, mr] : scene.Registry().view<const MeshRenderer>().each())
        {
            ++r.renderers;
            if (isDead(mr.ModelUUID)) ++r.deadModels;
            else if (mr.ModelUUID.IsValid()) named.insert(mr.ModelUUID);
            if (isDead(mr.MaterialUUID)) { ++r.deadMaterials; continue; }
            if (!mr.MaterialUUID.IsValid() || !seen.insert(mr.MaterialUUID).second) continue;
            named.insert(mr.MaterialUUID);
            const auto mat = AssetManager::GetAsset<Material>(mr.MaterialUUID);
            if (!mat) continue;
            u32 n = 0;
            for (const UUID& t : TexturesOf(*mat)) { if (isDead(t)) ++n; else named.insert(t); }
            r.deadTextures += n;
            if (n) ++r.texturedMaterials;
        }
        for (const UUID& id : named) if (AssetManager::LoadFailed(id) && !AssetManager::GetAsset<Asset>(id)) ++r.failedLoads;
        const UUID sky = scene.GetEnvironment().sky.hdri;
        r.deadSky = isDead(sky);
        if (sky.IsValid() && !r.deadSky && !ReadableSky(AssetDatabase::GetMetadata(sky).Path)) ++r.failedLoads;
        return r;
    }

    void Load(Scene& scene)
    {
        LH_PROFILE_FUNCTION();
        // GetAsset is a pure cache lookup, so without this walk nothing the scene names ever streams in.
        std::unordered_set<UUID, UUIDHash> requested;
        for (auto [e, mr] : scene.Registry().view<MeshRenderer>().each())
        {
            if (mr.ModelUUID.IsValid() && requested.insert(mr.ModelUUID).second && AssetDatabase::Exists(mr.ModelUUID))
                AssetManager::LoadAsync(mr.ModelUUID);
            if (!mr.MaterialUUID.IsValid() || !requested.insert(mr.MaterialUUID).second
                || !AssetDatabase::Exists(mr.MaterialUUID)) continue;
            if (auto mat = std::static_pointer_cast<Material>(AssetManager::LoadImmediate(mr.MaterialUUID)))
                for (const MapInfo& map : mat->GetTextures())
                    if (map.Uuid.IsValid() && AssetDatabase::Exists(map.Uuid)) AssetManager::LoadAsync(map.Uuid);
        }
    }

    Report LoadAndCheck(Scene& scene, const std::string& name)
    {
        Load(scene);
        const Report r = Check(scene);
        if (r.Any()) LH_LOG(Scene, error, "Scene '{}' has dead asset links: {}", name, r.Describe());
        return r;
    }

    std::vector<Relink> PlanMaterialRepair(const Scene& scene)
    {
        std::vector<Relink> links;
        for (auto [e, mr, id] : scene.Registry().view<const MeshRenderer, const ID>().each())
        {
            if (!IsDead(mr.MaterialUUID) || IsDead(mr.ModelUUID) || !mr.ModelUUID.IsValid()) continue;
            const auto model = std::static_pointer_cast<Model>(AssetManager::LoadImmediate(mr.ModelUUID));
            if (!model) continue;
            const UUID own = ModelReload::DefaultMaterial(*model, mr.MeshIndex);
            if (own.IsValid() && !IsDead(own)) links.push_back({ id.Value, mr.MaterialUUID, own });
        }
        return links;
    }

    void ApplyMaterials(Scene& scene, const std::vector<Relink>& links, bool undo)
    {
        std::unordered_map<UUID, UUID, UUIDHash> to;
        for (const Relink& l : links) to[l.entity] = undo ? l.before : l.after;
        for (auto [e, mr, id] : scene.Registry().view<MeshRenderer, const ID>().each())
        {
            const auto it = to.find(id.Value);
            if (it == to.end()) continue;
            mr.MaterialUUID = it->second;
        }
        if (undo) return;
        std::unordered_set<UUID, UUIDHash> loaded;
        for (const Relink& l : links)
            if (loaded.insert(l.after).second)
                if (auto mat = std::static_pointer_cast<Material>(AssetManager::LoadImmediate(l.after)))
                    for (const MapInfo& map : mat->GetTextures())
                        if (map.Uuid.IsValid() && AssetDatabase::Exists(map.Uuid)) AssetManager::LoadAsync(map.Uuid);
    }
}
